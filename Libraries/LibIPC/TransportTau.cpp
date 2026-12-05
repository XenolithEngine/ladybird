/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Array.h>
#include <AK/ScopeGuard.h>
#include <AK/StdLibExtras.h>
#include <LibIPC/Decoder.h>
#include <LibIPC/Encoder.h>
#include <LibIPC/RustFFI.h>
#include <LibIPC/TauTransportCallbacks.h>
#include <LibIPC/Transport.h>
#include <bit>
#include <libtau/caps.hpp>
#include <libtau/ipc.hpp>
#include <libtau/module.hpp>
#include <libtau/root.hpp>

namespace IPC {

namespace {

enum Label : u32 {
    Inline = 1,
    OutOfLine,
    Close,
    Accepted,
    Rejected,
    BootstrapPair,
};

constexpr size_t page_size = 4096;
constexpr size_t maximum_payload = 1024 * 1024;
constexpr size_t maximum_attachments = TAU_RECV_SLOTS;
constexpr u32 full_inline_base = 0x100;
constexpr size_t full_inline_capacity = (TAU_MSG_WORDS - (maximum_attachments + 1) / 2) * sizeof(u64);

size_t allocation_size(size_t size)
{
    size_t rounded = page_size;
    while (rounded < size)
        rounded *= 2;
    return rounded;
}

int round_trip(u32 endpoint, tau::ipc::Msg& message)
{
    auto result = tau::ipc::call(endpoint, message);
    if (result.status != TAU_OK)
        return EPIPE;
    if (result.notification || message.label != Accepted || message.length || message.caps)
        return EPROTO;
    return 0;
}

}

extern "C" int ipc_tau_send(u32 endpoint, ReadonlyBytes bytes, ReadonlySpan<u32> attachments)
{
    if (bytes.is_empty() || bytes.size() > maximum_payload || attachments.size() > maximum_attachments)
        return EMSGSIZE;

    tau::ipc::Msg message { .label = Inline, .length = 1, .w = { bytes.size() } };
    Array<u32, TAU_RECV_SLOTS> slots {};
    auto payload_slot = Attachment {};
    auto frame = Attachment {};
    size_t slot_count = 0;
    auto inline_capacity = (TAU_MSG_WORDS - 1 - (attachments.size() + 1) / 2) * sizeof(u64);
    // When every receive slot holds an attachment, the label carries the byte count.
    if (attachments.size() == maximum_attachments) {
        if (bytes.size() > full_inline_capacity)
            return EMSGSIZE;
        message.label = full_inline_base + bytes.size();
        message.length = ceil_div(bytes.size(), sizeof(u64));
        message.w[0] = 0;
        memcpy(message.w, bytes.data(), bytes.size());
    } else if (bytes.size() <= inline_capacity) {
        memcpy(message.w + 1, bytes.data(), bytes.size());
        message.length += ceil_div(bytes.size(), sizeof(u64));
    } else {
        message.label = OutOfLine;
        size_t size = allocation_size(bytes.size());
        i32 status;
        frame = Attachment::from_tau_slot(tau::root::pageAlloc(std::countr_zero(size / page_size), status));
        if (!frame.tau_slot())
            return ENOMEM;
        auto* mapping = tau::module::mapFrame(frame.tau_slot(), size);
        if (!mapping)
            return ENOMEM;
        memcpy(mapping, bytes.data(), bytes.size());
        memset(static_cast<u8*>(mapping) + bytes.size(), 0, size - bytes.size());
        tau::module::unmapFree(mapping);
        payload_slot = Attachment::from_tau_slot(tau::caps::copyOf(frame.tau_slot(), TAU_RIGHT_READ));
        if (!payload_slot.tau_slot())
            return ENOMEM;
        slots[slot_count++] = payload_slot.tau_slot();
    }
    for (auto attachment : attachments)
        slots[slot_count++] = attachment;
    message.caps = slot_count;
    for (size_t i = 0; i < slot_count; i += 2)
        message.w[message.length++] = tau::ipc::packSlots(slots[i], i + 1 < slot_count ? slots[i + 1] : 0);

    return round_trip(endpoint, message);
}

extern "C" void ipc_tau_send_close(u32 endpoint)
{
    tau::ipc::Msg message { .label = Close };
    (void)round_trip(endpoint, message);
}

static ErrorOr<Attachment> managed_tau_endpoint(StringView peer_name, u64& peer_badge)
{
    tau_root_managed_peer_args args {};
    if (peer_name.is_empty() || peer_name.length() >= sizeof(args.name) || peer_name.contains('\0'))
        return Error::from_errno(EINVAL);
    memcpy(args.name, peer_name.characters_without_null_termination(), peer_name.length());
    if (!tau::module::info().provides_count)
        return Error::from_string_literal("A managed Tau transport requires a receive endpoint");
    i32 status = 0;
    auto endpoint = tau::root::managedPeer(args.name, peer_badge, status);
    if (!endpoint)
        return Error::from_string_literal("Tau root refused the managed startup channel");
    return Attachment::from_tau_slot(endpoint);
}

ErrorOr<NonnullOwnPtr<Transport>> Transport::open_managed_tau(StringView peer_name)
{
    u64 peer_badge = 0;
    auto endpoint = TRY(managed_tau_endpoint(peer_name, peer_badge));
    auto transport = TRY(adopt_tau(move(endpoint)));
    transport->m_tau_peer_badge = peer_badge;
    return transport;
}

ErrorOr<NonnullOwnPtr<Transport>> Transport::connect_managed_tau(StringView peer_name, u64* badge, ReadonlyBytes startup)
{
    u64 peer_badge = 0;
    auto endpoint = TRY(managed_tau_endpoint(peer_name, peer_badge));
    auto pair = TRY(create_paired());
    MessageBuffer buffer;
    Encoder encoder { buffer };
    TRY(encoder.encode(pair.remote_handle));
    auto const& attachments = buffer.attachments();
    VERIFY(attachments.size() == 2 && buffer.data().is_empty());
    tau::ipc::Msg message {
        .label = BootstrapPair,
        .length = 1,
        .caps = 2,
        .w = { tau::ipc::packSlots(attachments[0].tau_slot(), attachments[1].tau_slot()) },
    };
    Attachment startup_frame;
    Attachment startup_read;
    if (!startup.is_empty()) {
        if (startup.size() > page_size)
            return Error::from_errno(EMSGSIZE);
        i32 status = 0;
        startup_frame = Attachment::from_tau_slot(tau::root::pageAlloc(0, status));
        if (!startup_frame.tau_slot())
            return Error::from_errno(ENOMEM);
        auto* mapping = tau::module::mapFrame(startup_frame.tau_slot(), page_size);
        if (!mapping)
            return Error::from_errno(ENOMEM);
        memset(mapping, 0, page_size);
        memcpy(mapping, startup.data(), startup.size());
        tau::module::unmapFree(mapping);
        startup_read = Attachment::from_tau_slot(tau::caps::copyOf(startup_frame.tau_slot(), TAU_RIGHT_READ));
        if (!startup_read.tau_slot())
            return Error::from_errno(ENOMEM);
        message.length = 3;
        message.caps = 3;
        message.w[1] = message.w[0];
        message.w[0] = startup.size();
        message.w[2] = tau::ipc::packSlots(startup_read.tau_slot());
    }
    auto error = round_trip(endpoint.tau_slot(), message);
    if (error)
        return Error::from_errno(error);
    if (badge)
        *badge = peer_badge;
    return move(pair.local);
}

ErrorOr<NonnullOwnPtr<Transport>> Transport::accept_managed_tau(StringView controller_name, ByteBuffer* startup)
{
    u64 controller_badge = 0;
    auto controller = TRY(managed_tau_endpoint(controller_name, controller_badge));
    auto const& info = tau::module::info();
    i32 status = 0;
    auto reply = Attachment::from_tau_slot(tau::root::reply(status));
    if (!reply.tau_slot())
        return Error::from_errno(ENOMEM);
    for (;;) {
        tau::ipc::Msg message;
        auto received = tau::ipc::recv(info.provides[0], reply.tau_slot(), message);
        if (received.status != TAU_OK)
            return Error::from_errno(EPIPE);
        if (received.notification)
            continue;
        ScopeGuard drop_received = [] { tau::module::dropReceived(); };
        bool has_startup = message.length == 3 && message.caps == 3 && message.w[0] && message.w[0] <= page_size;
        bool pair_only = message.length == 1 && message.caps == 2;
        if (received.badge != controller_badge || message.label != BootstrapPair || !(startup ? has_startup : pair_only)) {
            (void)tau::ipc::reply(reply.tau_slot(), { .label = Rejected });
            continue;
        }
        auto transport = [&]() -> ErrorOr<NonnullOwnPtr<Transport>> {
            Queue<Attachment> attachments;
            for (u32 i = 0; i < 2; ++i)
                attachments.enqueue(Attachment::from_tau_slot(tau::module::takeReceived(tau::ipc::slotAt(message, i))));
            FixedMemoryStream payload { ReadonlyBytes {} };
            Decoder decoder { payload, attachments };
            auto handle = TRY(decoder.decode<TransportHandle>());
            if (startup) {
                auto frame = Attachment::from_tau_slot(tau::module::takeReceived(tau::ipc::slotAt(message, 2)));
                tau_cspace_identify_results identity {};
                if (!frame.tau_slot()
                    || tau::sys::cspaceIdentify(info.cspace, frame.tau_slot(), identity) != TAU_OK
                    || identity.info.type != TAU_OBJ_FRAME || identity.info.a != 12 || identity.info.c
                    || identity.info.rights != TAU_RIGHT_READ)
                    return Error::from_errno(EPROTO);
                auto* mapping = static_cast<u8*>(tau::module::mapFrame(frame.tau_slot(), page_size, 0, 0));
                if (!mapping)
                    return Error::from_errno(ENOMEM);
                ScopeGuard unmap = [&] { tau::module::unmapFree(mapping); };
                *startup = TRY(ByteBuffer::copy({ mapping, message.w[0] }));
            }
            return handle.create_transport();
        }();
        if (tau::ipc::reply(reply.tau_slot(), { .label = transport.is_error() ? Rejected : Accepted }) == TAU_OK)
            return transport;
    }
}

ErrorOr<Transport::ShouldShutdown> Transport::receive_tau(u32 receive_endpoint, u32 reply_slot)
{
    tau::ipc::Msg message;
    auto received = tau::ipc::recv(receive_endpoint, reply_slot, message);
    if (received.status != TAU_OK) {
        tau_peer_closed();
        if (received.status == TAU_EDELETED)
            return ShouldShutdown::Yes;
        return Error::from_string_literal("Transport: Tau receive failed");
    }
    if (received.notification)
        return ShouldShutdown::No;

    ScopeGuard drop_received = [] { tau::module::dropReceived(); };
    auto reply = [&](Label label) {
        return tau::ipc::reply(reply_slot, { .label = label });
    };
    if (m_tau_peer_badge.has_value() && received.badge != *m_tau_peer_badge) {
        (void)reply(Rejected);
        return ShouldShutdown::No;
    }
    if (message.label == Close && !message.length && !message.caps) {
        tau_peer_closed();
        (void)reply(Accepted);
        return ShouldShutdown::Yes;
    }

    auto deliver = [&]() -> bool {
        auto full_inline = message.label > full_inline_base && message.label <= full_inline_base + full_inline_capacity;
        auto prefix_words = full_inline ? 0u : 1u;
        if (message.caps > TAU_RECV_SLOTS || message.length > TAU_MSG_WORDS
            || message.length < prefix_words + (message.caps + 1) / 2
            || (full_inline && message.caps != maximum_attachments))
            return false;
        auto size = full_inline ? message.label - full_inline_base : message.w[0];
        if (!size || size > maximum_payload)
            return false;
        Attachment frame;
        void* mapping = nullptr;
        ScopeGuard unmap = [&] {
            if (mapping)
                tau::module::unmapFree(mapping);
        };
        auto const* bytes = reinterpret_cast<u8 const*>(message.w + prefix_words);
        size_t first_attachment = 0;
        if (message.label == OutOfLine) {
            if (!message.caps || message.length != 1 + (message.caps + 1) / 2)
                return false;
            frame = Attachment::from_tau_slot(tau::module::takeReceived(tau::ipc::slotAt(message, 0)));
            auto frame_size = allocation_size(size);
            tau_cspace_identify_results identity {};
            if (!frame.tau_slot()
                || tau::sys::cspaceIdentify(tau::module::info().cspace, frame.tau_slot(), identity) != TAU_OK
                || identity.info.type != TAU_OBJ_FRAME || identity.info.c
                || identity.info.a != static_cast<u64>(std::countr_zero(frame_size))
                || !(identity.info.rights & TAU_RIGHT_READ) || (identity.info.rights & TAU_RIGHT_WRITE))
                return false;
            mapping = tau::module::mapFrame(frame.tau_slot(), frame_size, 0, 0);
            if (!mapping)
                return false;
            bytes = static_cast<u8 const*>(mapping);
            first_attachment = 1;
        } else if ((!full_inline && message.label != Inline)
            || message.length != prefix_words + ceil_div(size, sizeof(u64)) + (message.caps + 1) / 2) {
            return false;
        }

        Vector<Attachment, maximum_attachments> attachments;
        if (message.caps - first_attachment > maximum_attachments)
            return false;
        for (size_t i = first_attachment; i < message.caps; ++i) {
            auto slot = tau::module::takeReceived(tau::ipc::slotAt(message, i));
            if (!slot)
                return false;
            attachments.append(Attachment::from_tau_slot(slot));
        }
        Array<RawAttachment, maximum_attachments> raw {};
        for (size_t i = 0; i < attachments.size(); ++i)
            raw[i] = { static_cast<int>(attachments[i].release_tau_slot()), RawAttachment::TauCapability };
        FFI::ipc_transport_deliver_tau(m_transport, { bytes, size }, { raw.data(), attachments.size() });
        return true;
    };
    auto accepted = deliver();
    (void)reply(accepted ? Accepted : Rejected);
    return ShouldShutdown::No;
}

void Transport::tau_peer_closed()
{
    FFI::ipc_transport_tau_peer_closed(m_transport);
}

}
