/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibIPC/StartupTransport.h>
#include <LibIPC/Transport.h>

#if defined(AK_OS_TAU)
#    include <AK/ScopeGuard.h>
#    include <AK/Time.h>
#    include <LibCore/System.h>
#    include <LibIPC/Decoder.h>
#    include <LibIPC/Encoder.h>
#    include <libtau/module.hpp>
#    include <libtau/root.hpp>
#    undef PAGE_SIZE
#    include <tau_root_client.hpp>
#elif defined(AK_OS_MACOS)
#    include <LibIPC/TransportBootstrapMach.h>
#else
#    include <LibCore/InheritedHandles.h>
#endif

#if !defined(AK_OS_MACOS) && !defined(AK_OS_WINDOWS)
#    include <LibCore/Socket.h>
#endif

#if defined(AK_OS_WINDOWS)
#    include <LibCore/AccessBroker.h>
#    include <LibIPC/HandleBroker.h>
#endif

namespace IPC {

#if defined(AK_OS_MACOS)

ErrorOr<NonnullOwnPtr<Transport>> take_over_startup_transport(StringView mach_server_name)
{
    auto ports = TRY(bootstrap_transport_from_mach_server(mach_server_name));
    return Transport::create(move(ports.receive_right), move(ports.send_right));
}

#elif defined(AK_OS_TAU)

ErrorOr<ManagedTauState> managed_tau_service(StringView name, ManagedTauAction action)
{
    tau_root_managed_service_args args {};
    if (name.is_empty() || name.length() >= sizeof(args.name) || name.contains('\0'))
        return Error::from_errno(EINVAL);
    memcpy(args.name, name.characters_without_null_termination(), name.length());
    args.action = to_underlying(action);
    tau_root_managed_service_results result {};
    if (tau::iface::tau_root::Client(tau::module::info().root).managedService(args, result) != 0)
        return Error::from_string_literal("Tau root refused the managed service operation");
    return ManagedTauState { result.instance, (result.flags & MODULE_RUNNING) != 0 };
}

ErrorOr<NonnullOwnPtr<Transport>> start_managed_tau_service(StringView name, StringView interface, Vector<ByteString> const& arguments, pid_t& pid, u32& instance)
{
    auto state = TRY(managed_tau_service(name, ManagedTauAction::Start));
    ArmedScopeGuard stop = [&] { (void)managed_tau_service(name, ManagedTauAction::Stop); };
    auto deadline = MonotonicTime::now() + AK::Duration::from_seconds(5);
    while (!state.running) {
        if (MonotonicTime::now() >= deadline)
            return Error::from_errno(ETIMEDOUT);
        TRY(Core::System::sleep_ms(5));
        state = TRY(managed_tau_service(name, ManagedTauAction::Inspect));
    }
    u64 badge = 0;
    i32 status = 0;
    auto endpoint = Attachment::from_tau_slot(tau::root::lookup(interface.to_byte_string().characters(), false, status));
    if (!endpoint.tau_slot())
        return Error::from_string_literal("The managed service has no provides endpoint");
    MessageBuffer startup;
    Encoder encoder { startup };
    TRY(encoder.encode(arguments));
    auto transport = TRY(Transport::connect_managed_tau(name, &badge, startup.data().span()));
    // Root's managed badge carries the one-based module index used by getpid().
    pid = static_cast<pid_t>(static_cast<u32>(badge));
    instance = state.instance;
    stop.disarm();
    return transport;
}

Vector<StringView> ManagedTauStartup::argument_views(StringView program) const
{
    Vector<StringView> result;
    result.ensure_capacity(arguments.size() + 1);
    result.unchecked_append(program);
    for (auto const& argument : arguments)
        result.unchecked_append(argument);
    return result;
}

ErrorOr<ManagedTauStartup> take_over_managed_tau_startup(StringView controller)
{
    ByteBuffer startup;
    auto transport = TRY(Transport::accept_managed_tau(controller, &startup));
    FixedMemoryStream stream { startup.bytes() };
    Queue<Attachment> attachments;
    Decoder decoder { stream, attachments };
    auto arguments = TRY(decoder.decode_with_max_size<Vector<ByteString>>(128));
    if (!stream.is_eof())
        return Error::from_string_literal("Invalid arguments from the managed Tau controller");
    return ManagedTauStartup { move(transport), move(arguments) };
}

ErrorOr<NonnullOwnPtr<Transport>> take_over_startup_transport(StringView)
{
    return Error::from_string_literal("Tau services must take over a managed startup transport");
}

#else

#    if defined(AK_OS_WINDOWS)
// NB: A process takes over what it was spawned with on its main thread, before it starts any other.
static bool s_took_over_handle_broker { false };

ErrorOr<void> take_over_startup_handle_broker()
{
    if (s_took_over_handle_broker)
        return {};

    auto channel = TRY(Core::take_inherited_handle("handle-broker"sv));
    auto broker = TRY(HandleBrokerClient::create(to_fd(channel.release())));
    // NB: The broker lives for as long as this process does.
    Core::AccessBroker::install(*broker);
    HandleBroker::install(move(broker));
    s_took_over_handle_broker = true;
    return {};
}

ErrorOr<Core::Handle> take_over_startup_descriptor()
{
    TRY(take_over_startup_handle_broker());
    return Core::take_inherited_handle("ipc"sv);
}
#    endif

ErrorOr<NonnullOwnPtr<Transport>> take_over_startup_transport(StringView)
{
#    if defined(AK_OS_WINDOWS)
    return Transport::adopt_pipe(TRY(take_over_startup_descriptor()));
#    else
    auto socket = TRY(Core::LocalSocket::adopt(TRY(Core::take_inherited_socket("ipc"sv))));
    return Transport::from_socket(move(socket));
#    endif
}

#endif

}
