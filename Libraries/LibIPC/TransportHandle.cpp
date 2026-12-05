/*
 * Copyright (c) 2026, Aliaksandr Kalenik <kalenik.aliaksandr@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/System.h>
#include <LibIPC/Attachment.h>
#include <LibIPC/Decoder.h>
#include <LibIPC/Encoder.h>
#include <LibIPC/Transport.h>
#include <LibIPC/TransportHandle.h>

#if defined(AK_OS_WINDOWS)
#    include <LibIPC/HandleBroker.h>
#elif defined(AK_OS_TAU)
#    include <libtau/caps.hpp>
#    include <libtau/module.hpp>
#    include <libtau/root.hpp>
#else
#    include <sys/socket.h>
#endif

namespace IPC {

#if !defined(AK_OS_TAU)
static ErrorOr<void> encode_unprocessed(Encoder& encoder, ByteBuffer const& bytes, Vector<Attachment>& attachments)
{
    TRY(encoder.encode(bytes));
    TRY(encoder.encode_size(attachments.size()));
    for (auto& attachment : attachments)
        TRY(encoder.append_attachment(move(attachment)));
    attachments.clear();
    return {};
}

static ErrorOr<void> decode_unprocessed(Decoder& decoder, ByteBuffer& bytes, Vector<Attachment>& attachments)
{
    bytes = TRY(decoder.decode<ByteBuffer>());
    auto attachment_count = TRY(decoder.decode_size());
    if (attachment_count > decoder.attachments().size())
        return Error::from_string_literal("TransportHandle::decode: Missing attachments");
    TRY(attachments.try_ensure_capacity(attachment_count));
    for (size_t i = 0; i < attachment_count; ++i)
        attachments.unchecked_append(decoder.attachments().dequeue());
    return {};
}
#endif

#if defined(AK_OS_MACOS) || defined(AK_OS_IOS)

TransportHandle::TransportHandle(Core::MachPort receive_right, Core::MachPort send_right)
    : m_receive_right(move(receive_right))
    , m_send_right(move(send_right))
{
    VERIFY(MACH_PORT_VALID(m_receive_right.port()));
    // NB: The send right is MACH_PORT_DEAD if the peer closed its end while this handle was in flight. The transport
    // built from it has nobody to send to — but it still reads whatever the peer sent before closing, and then the
    // no-senders notification reports the peer gone. WebKit's Connection::receiveSourceEventHandler does the same for
    // a connection whose send right arrives dead.
    VERIFY(m_send_right.port() != MACH_PORT_NULL);
}

ErrorOr<NonnullOwnPtr<Transport>> TransportHandle::create_transport() const
{
    VERIFY(MACH_PORT_VALID(m_receive_right.port()));
    VERIFY(m_send_right.port() != MACH_PORT_NULL);
    return Transport::create(move(m_receive_right), move(m_send_right));
}

ErrorOr<TransportHandlePair> TransportHandle::create_pair()
{
    auto port_a_receive_right = TRY(Core::MachPort::create_with_right(Core::MachPort::PortRight::Receive));
    auto port_a_send_right = TRY(port_a_receive_right.insert_right(Core::MachPort::MessageRight::MakeSend));
    auto port_b_receive_right = TRY(Core::MachPort::create_with_right(Core::MachPort::PortRight::Receive));
    auto port_b_send_right = TRY(port_b_receive_right.insert_right(Core::MachPort::MessageRight::MakeSend));

    // Either end may be written to before the other has constructed its transport.
    Transport::raise_receive_queue_limit(port_a_receive_right);
    Transport::raise_receive_queue_limit(port_b_receive_right);

    return TransportHandlePair {
        TransportHandle { move(port_a_receive_right), move(port_b_send_right) },
        TransportHandle { move(port_b_receive_right), move(port_a_send_right) },
    };
}

template<>
ErrorOr<void> encode(Encoder& encoder, TransportHandle const& handle)
{
    mach_port_t send_port = handle.m_send_right.port();
    mach_port_t receive_port = handle.m_receive_right.port();
    // NB: A dead send right is fine to pass along; the next owner finds the peer gone, same as this one did.
    if (send_port == MACH_PORT_NULL || receive_port == MACH_PORT_NULL || receive_port == MACH_PORT_DEAD)
        return Error::from_string_literal("TransportHandle::encode: Invalid Mach port(s)");

    TRY(encoder.append_attachment(Attachment::from_mach_port(move(handle.m_receive_right), Core::MachPort::MessageRight::MoveReceive)));
    TRY(encoder.append_attachment(Attachment::from_mach_port(move(handle.m_send_right), Core::MachPort::MessageRight::MoveSend)));
    return encode_unprocessed(encoder, handle.m_unprocessed_bytes, handle.m_unprocessed_attachments);
}

template<>
ErrorOr<TransportHandle> decode(Decoder& decoder)
{
    // The attachments come from the peer, so a message that lacks them, or carries other rights in their place, is
    // a malformed message to reject, not an invariant of ours to assert.
    auto& attachments = decoder.attachments();
    auto recv_attachment = TRY(attachments.try_dequeue());
    auto send_attachment = TRY(attachments.try_dequeue());
    if (recv_attachment.message_right() != Core::MachPort::MessageRight::MoveReceive)
        return Error::from_string_literal("TransportHandle::decode: Expected a receive right");
    if (send_attachment.message_right() != Core::MachPort::MessageRight::MoveSend)
        return Error::from_string_literal("TransportHandle::decode: Expected a send right");
    auto receive_right = recv_attachment.release_mach_port();
    auto send_right = send_attachment.release_mach_port();
    // The kernel passes a dead name along with whatever disposition the sender gave it, but a receive right can't have
    // died in flight the way a send right can.
    if (!MACH_PORT_VALID(receive_right.port()))
        return Error::from_string_literal("TransportHandle::decode: Expected a live receive right");
    if (send_right.port() == MACH_PORT_NULL)
        return Error::from_string_literal("TransportHandle::decode: Expected a send right");
    TransportHandle handle { move(receive_right), move(send_right) };
    TRY(decode_unprocessed(decoder, handle.m_unprocessed_bytes, handle.m_unprocessed_attachments));
    return handle;
}

#elif defined(AK_OS_TAU)

namespace {

constexpr u32 receive_rights = TAU_RIGHT_READ | TAU_RIGHT_SHUTDOWN;
constexpr u32 send_rights = TAU_RIGHT_WRITE | TAU_RIGHT_GRANT | TAU_RIGHT_SHUTDOWN;

bool has_endpoint_rights(Attachment const& attachment, u32 rights)
{
    tau_cspace_identify_results identity {};
    return attachment.tau_slot()
        && tau::sys::cspaceIdentify(tau::module::info().cspace, attachment.tau_slot(), identity) == TAU_OK
        && identity.info.type == TAU_OBJ_ENDPOINT && identity.info.rights == rights;
}

}

TransportHandle::TransportHandle(Attachment receive_endpoint, Attachment send_endpoint)
    : m_receive_endpoint(move(receive_endpoint))
    , m_send_endpoint(move(send_endpoint))
{
}

TransportHandle::~TransportHandle()
{
    shutdown_tau();
}

TransportHandle& TransportHandle::operator=(TransportHandle&& other)
{
    if (this != &other) {
        shutdown_tau();
        m_receive_endpoint = move(other.m_receive_endpoint);
        m_send_endpoint = move(other.m_send_endpoint);
    }
    return *this;
}

void TransportHandle::shutdown_tau()
{
    if (!m_receive_endpoint.tau_slot() && !m_send_endpoint.tau_slot())
        return;
    auto cspace = tau::module::info().cspace;
    if (m_receive_endpoint.tau_slot())
        (void)tau::sys::cspaceEndpointShutdown(cspace, m_receive_endpoint.tau_slot());
    if (m_send_endpoint.tau_slot())
        (void)tau::sys::cspaceEndpointShutdown(cspace, m_send_endpoint.tau_slot());
}

ErrorOr<NonnullOwnPtr<Transport>> TransportHandle::create_transport() const
{
    if (!m_receive_endpoint.tau_slot() || !m_send_endpoint.tau_slot())
        return Error::from_errno(EBADF);
    return Transport::adopt_paired_tau(move(m_receive_endpoint), move(m_send_endpoint));
}

ErrorOr<TransportHandlePair> TransportHandle::create_pair()
{
    i32 status = 0;
    auto a = Attachment::from_tau_slot(tau::root::endpointAlloc(status));
    auto b = Attachment::from_tau_slot(tau::root::endpointAlloc(status));
    if (!a.tau_slot() || !b.tau_slot())
        return Error::from_errno(ENOMEM);
    auto receive_a = Attachment::from_tau_slot(tau::caps::copyOf(a.tau_slot(), receive_rights));
    auto send_a = Attachment::from_tau_slot(tau::caps::copyOf(a.tau_slot(), send_rights));
    auto receive_b = Attachment::from_tau_slot(tau::caps::copyOf(b.tau_slot(), receive_rights));
    auto send_b = Attachment::from_tau_slot(tau::caps::copyOf(b.tau_slot(), send_rights));
    if (!receive_a.tau_slot() || !send_a.tau_slot() || !receive_b.tau_slot() || !send_b.tau_slot())
        return Error::from_errno(ENOMEM);
    return TransportHandlePair {
        TransportHandle { move(receive_a), move(send_b) },
        TransportHandle { move(receive_b), move(send_a) },
    };
}

template<>
ErrorOr<void> encode(Encoder& encoder, TransportHandle const& handle)
{
    if (!handle.m_receive_endpoint.tau_slot() || !handle.m_send_endpoint.tau_slot())
        return Error::from_errno(EBADF);
    auto receive = Attachment::from_tau_slot(tau::caps::copyOf(handle.m_receive_endpoint.tau_slot(), receive_rights));
    auto send = Attachment::from_tau_slot(tau::caps::copyOf(handle.m_send_endpoint.tau_slot(), send_rights));
    if (!receive.tau_slot() || !send.tau_slot())
        return Error::from_errno(ENOMEM);
    TRY(encoder.append_attachment(move(receive)));
    TRY(encoder.append_attachment(move(send)));
    handle.m_receive_endpoint = {};
    handle.m_send_endpoint = {};
    return {};
}

template<>
ErrorOr<TransportHandle> decode(Decoder& decoder)
{
    auto receive = TRY(decoder.attachments().try_dequeue());
    auto send = TRY(decoder.attachments().try_dequeue());
    if (!has_endpoint_rights(receive, receive_rights) || !has_endpoint_rights(send, send_rights))
        return Error::from_string_literal("TransportHandle: Invalid Tau endpoint rights");
    return TransportHandle { move(receive), move(send) };
}

#else

TransportHandle::TransportHandle(File file)
    : m_file(move(file))
{
}

TransportHandle::TransportHandle(File file, ByteBuffer unprocessed_bytes, Vector<Attachment> unprocessed_attachments)
    : m_file(move(file))
    , m_unprocessed_bytes(move(unprocessed_bytes))
    , m_unprocessed_attachments(move(unprocessed_attachments))
{
}

ErrorOr<NonnullOwnPtr<Transport>> TransportHandle::create_transport() const
{
#    if defined(AK_OS_WINDOWS)
    auto attachment = m_file.take_attachment();
    if (attachment.is_socket())
        return Transport::adopt_socket(attachment.release_socket(), move(m_unprocessed_bytes), move(m_unprocessed_attachments));
    if (!m_unprocessed_attachments.is_empty())
        return Error::from_string_literal("Transport: A Windows transport hands over no attachments");
    return Transport::adopt_pipe(attachment.release_handle(), move(m_unprocessed_bytes));
#    else
    return Transport::adopt_fd(m_file.take_fd(), move(m_unprocessed_bytes), move(m_unprocessed_attachments));
#    endif
}

ErrorOr<TransportHandlePair> TransportHandle::create_pair()
{
#    if defined(AK_OS_WINDOWS)
    // NB: A pipe has a name while it is made, which a process in a sandbox may not give anything, so the broker makes it.
    auto ends = TRY(HandleBroker::the().make_pipe(HandleBroker::Pipe::Duplex));
    return TransportHandlePair { TransportHandle { File::adopt_handle(move(ends[0])) }, TransportHandle { File::adopt_handle(move(ends[1])) } };
#    else
    auto sockets = TRY(Core::System::socketpair(AF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC, 0));
    return TransportHandlePair { TransportHandle { File::adopt_socket(move(sockets[0])) }, TransportHandle { File::adopt_socket(move(sockets[1])) } };
#    endif
}

template<>
ErrorOr<void> encode(Encoder& encoder, TransportHandle const& handle)
{
    TRY(encoder.encode(handle.m_file));
    return encode_unprocessed(encoder, handle.m_unprocessed_bytes, handle.m_unprocessed_attachments);
}

template<>
ErrorOr<TransportHandle> decode(Decoder& decoder)
{
    TransportHandle handle { TRY(decoder.decode<File>()) };
    TRY(decode_unprocessed(decoder, handle.m_unprocessed_bytes, handle.m_unprocessed_attachments));
    return handle;
}

#endif

}
