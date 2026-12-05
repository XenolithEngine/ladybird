/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/BackingStoreFactory.h>
#include <Compositor/ConnectionFromClient.h>
#include <Compositor/FontSkia.h>
#include <Compositor/MainDispatchQueue.h>
#include <Compositor/Sandbox.h>
#include <Compositor/SkiaBackendContext.h>
#include <LibCore/ArgsParser.h>
#include <LibCore/CrashHandler.h>
#include <LibCore/EventLoop.h>
#include <LibCore/Platform/TaskRole.h>
#include <LibCore/Platform/ThreadQoS.h>
#include <LibCore/Process.h>
#include <LibCore/Resource.h>
#include <LibCore/ResourceImplementationFile.h>
#include <LibCore/StatsLog.h>
#include <LibCore/System.h>
#include <LibGfx/Font/Font.h>
#include <LibGfx/GpuDeviceIdentity.h>
#include <LibIPC/SingleServer.h>
#include <LibMain/Main.h>
#include <LibPlatformFeatures/ProcessFeatures.h>

#if defined(AK_OS_TAU)
#    include <AK/LexicalPath.h>
#    include <libtau/module.hpp>
#    include <thread>

struct TauStartupConfig {
    StringView resource_root;
    StringView managed_peer;
    bool private_control;
};

static ErrorOr<TauStartupConfig> tau_startup_config()
{
    constexpr auto resource_header = "ladybird-compositor-v1\n"sv;
    constexpr auto managed_header = "ladybird-compositor-v2\n"sv;
    constexpr auto private_header = "ladybird-compositor-v3\n"sv;
    auto const& info = tau::module::info();
    if (info.version < 5 || !info.data_count)
        return Error::from_string_literal("Compositor resource configuration is missing");
    auto const& data = info.data[0];
    if (!data.va || data.size > 4096)
        return Error::from_string_literal("Invalid Compositor resource configuration");
    StringView config { reinterpret_cast<char const*>(data.va), static_cast<size_t>(data.size) };
    bool private_control = config.starts_with(private_header);
    auto header = private_control ? private_header : (config.starts_with(managed_header) ? managed_header : resource_header);
    if (!config.starts_with(header) || !config.ends_with('\n') || config.length() <= header.length())
        return Error::from_string_literal("Invalid Compositor resource configuration");
    auto root = config.substring_view(header.length(), config.length() - header.length() - 1);
    StringView peer;
    if (header != resource_header) {
        auto separator = root.find('\n');
        if (!separator.has_value())
            return Error::from_string_literal("Missing Compositor managed peer");
        peer = root.substring_view(*separator + 1);
        if (peer.is_empty() || peer.contains('\n'))
            return Error::from_string_literal("Invalid Compositor managed peer");
        root = root.substring_view(0, *separator);
    }
    if (!LexicalPath::is_absolute_path(root) || root == "/"sv || root.contains('\0') || root.contains('\n')
        || LexicalPath::canonicalized_path(root.to_byte_string()) != root)
        return Error::from_string_literal("Invalid Compositor resource root");
    return TauStartupConfig { root, peer, private_control };
}
#endif

ErrorOr<int> ladybird_main(Main::Arguments arguments)
{
#if !defined(AK_OS_WINDOWS)
    MUST(Core::System::signal(SIGPIPE, SIG_IGN));
#endif

    AK::set_rich_debug_enabled(true);

    StringView mach_server_name;
    StringView cache_path;
#if defined(AK_OS_TAU)
    auto config = TRY(tau_startup_config());
    StringView resource_root = config.resource_root;
    Optional<IPC::ManagedTauStartup> startup;
    Vector<StringView> command_line;
    if (config.private_control) {
        startup = TRY(IPC::take_over_managed_tau_startup(config.managed_peer));
        command_line = startup->argument_views("ladybird-gpu"sv);
        arguments = { .argc = static_cast<int>(command_line.size()), .strings = command_line.span() };
    }
#else
    StringView resource_root;
#endif
    bool wait_for_debugger = false;
    bool enable_test_mode = false;
    StringView platform_features;
    bool force_fontconfig = false;
    bool disable_sandbox = false;
    StringView gpu_device;

    int crash_report_fd = -1;
    StringView stats_log_directory;
    Core::ArgsParser args_parser;
    args_parser.add_option(stats_log_directory, "Directory for process statistics (JSON lines)", "stats-log-dir", 0, "path");
    args_parser.add_option(crash_report_fd, "Descriptor for anonymous crash diagnostics", "crash-report-fd", 0, "fd");
    args_parser.add_option(mach_server_name, "Mach server name", "mach-server-name", 0, "mach_server_name");
    args_parser.add_option(cache_path, "Path to the profile cache", "cache-path", 0, "path");
    args_parser.add_option(resource_root, "Path to the browser's resources", "resource-root", 0, "path");
    args_parser.add_option(wait_for_debugger, "Wait for debugger", "wait-for-debugger");
    args_parser.add_option(enable_test_mode, "Enable test mode", "test-mode");
    args_parser.add_option(platform_features, "The platform features the Browser decided this process may use", "platform-features", 0, "feature,...");
    args_parser.add_option(force_fontconfig, "Force using fontconfig for font loading", "force-fontconfig");
    args_parser.add_option(disable_sandbox, "Disable process sandboxing", "disable-sandbox");
    args_parser.add_option(gpu_device, "The GPU to paint on, as the presentation identifies it", "gpu-device", 0, "identity");
    StringView drm_format_modifiers;
    args_parser.add_option(drm_format_modifiers, "The DRM format modifiers the presentation can import from that GPU", "drm-format-modifiers", 0, "hex,...");
    args_parser.parse(arguments);

    auto stats_log = TRY(Core::StatsLog::create(stats_log_directory, "ladybird-gpu"sv));

#if defined(AK_OS_TAU)
    if (resource_root != config.resource_root)
        return Error::from_string_literal("Compositor resources must match the signed configuration");
#else
    if (resource_root.is_empty())
        return Error::from_string_literal("--resource-root is required");
#endif

    PlatformFeatures::ProcessFeatures::initialize_for_current_process(TRY(PlatformFeatures::ProcessFeatures::from_string(PlatformFeatures::FeatureProcess::Compositor, platform_features)));
    auto const& features = PlatformFeatures::ProcessFeatures::the();

    Optional<Gfx::GpuDeviceIdentity> preferred_gpu_device;
    if (!gpu_device.is_empty()) {
        preferred_gpu_device = Gfx::GpuDeviceIdentity::from_string(gpu_device);
        if (!preferred_gpu_device.has_value())
            return Error::from_string_literal("Malformed GPU device identity");
    }

    if (!drm_format_modifiers.is_empty()) {
        Vector<u64> modifiers;
        for (auto modifier : drm_format_modifiers.split_view(',')) {
            auto value = modifier.to_number<u64>(TrimWhitespace::No, 16);
            if (!value.has_value())
                return Error::from_string_literal("Malformed DRM format modifier");
            modifiers.append(*value);
        }
        Compositor::set_presentation_drm_format_modifiers(move(modifiers));
    }

    if (crash_report_fd >= 0) {
        if (auto result = Core::CrashHandler::initialize(crash_report_fd); result.is_error())
            warnln("Could not install crash report handler: {}", result.error());
    }

    if (wait_for_debugger)
        Core::Process::wait_for_debugger_and_break();

    if (auto result = Core::Platform::adopt_foreground_application_task_role(); result.is_error())
        warnln("Could not adopt the foreground application task role: {}", result.error());
    if (auto result = Core::Platform::set_current_thread_qos(Core::Platform::ThreadQoS::UserInteractive); result.is_error())
        warnln("Could not set main thread QoS: {}", result.error());

    if (enable_test_mode)
        Compositor::use_test_font_rendering();

    Core::ResourceImplementation::install(make<Core::ResourceImplementationFile>(TRY(String::from_utf8(resource_root))));
#if defined(AK_OS_TAU)
    auto default_font = TRY(Core::Resource::load_from_uri("resource://fonts/SerenitySans-Regular.ttf"sv));
    if (!default_font->is_file() || default_font->data().is_empty())
        return Error::from_string_literal("Compositor bundled font is empty");
    dbgln("Compositor loaded its bundled font from {} ({} bytes)", resource_root, default_font->data().size());
#endif
    if (force_fontconfig)
        Compositor::set_font_rasterizer(Compositor::FontRasterizer::FreeType);

#if defined(AK_OS_LINUX)
    // NB: The GPU driver starts threads, and Landlock does not confine a thread that already runs. Seccomp covers every
    //     thread, so the rest of the sandbox can wait until the driver is done with the syscalls that only its setup uses.
    if (!disable_sandbox)
        TRY(Compositor::restrict_filesystem(resource_root));
#endif

    // Test results must not depend on which of Skia's raster pipelines the CPU that runs them gets.
    if (!enable_test_mode)
        Gfx::SkiaBackendContext::initialize_cpu_raster_for_this_cpu();
    if (features.is_enabled(PlatformFeatures::Feature::GpuPainting))
        Gfx::SkiaBackendContext::initialize_gpu_backend(preferred_gpu_device);
    auto skia_backend_context = Gfx::SkiaBackendContext::the_main_thread_context();

    auto& event_loop = Core::EventLoop::initialize_for_current_thread();
#ifdef AK_OS_MACOS
    if (auto result = Compositor::drain_main_dispatch_queue_in_event_loop(); result.is_error())
        warnln("Unable to drain the main dispatch queue, so HDR video will not show: {}", result.error());
#endif

    Core::CrashHandler::refresh_loaded_images();

    if (!disable_sandbox)
        TRY(Compositor::apply_sandbox(mach_server_name, cache_path, resource_root));

    Optional<Gfx::GpuDeviceIdentity> gpu_device_identity;
    Optional<Gfx::DrmRenderNode> gpu_render_node;
#ifdef USE_VULKAN_DMABUF_IMAGES
    // Hardware decoding only starts once the GPU it decodes on is named, which is only done when its frames can be imported.
    if (skia_backend_context && features.is_enabled(PlatformFeatures::Feature::YCbCrImport) && skia_backend_context->vulkan_context().can_sample_through_ycbcr_conversion) {
        gpu_device_identity = skia_backend_context->vulkan_context().device_identity;
        gpu_render_node = skia_backend_context->vulkan_context().render_node;
    }
#endif

    auto transport = TRY(
#if defined(AK_OS_TAU)
        startup.has_value() ? ErrorOr<NonnullOwnPtr<IPC::Transport>> { move(startup->transport) } :
        !config.managed_peer.is_empty() ? IPC::Transport::open_managed_tau(config.managed_peer) :
#endif
                                 IPC::take_over_startup_transport(mach_server_name));
    auto client = IPC::new_client_connection<Compositor::ConnectionFromClient>(
        move(transport), move(skia_backend_context), enable_test_mode);
#if defined(AK_OS_TAU)
    if (!config.managed_peer.is_empty() && !config.private_control) {
        // The receiver and connection live until the module exits.
        std::thread([&transport = client->transport()] {
            auto const& info = tau::module::info();
            for (;;) {
                auto received = transport.receive_tau(info.provides[0], info.reply);
                if (received.is_error() || received.value() == IPC::Transport::ShouldShutdown::Yes)
                    return;
            }
        }).detach();
    }
#endif
    client->async_gpu_device_reported(move(gpu_device_identity), gpu_render_node);

    if (stats_log)
        stats_log->start_sampling([](JsonObject& values) {
            if (auto context = Gfx::SkiaBackendContext::the_main_thread_context())
                values.set("gpu.skia_resource_cache_bytes"sv, context->resource_cache_bytes());
        });

    auto status = event_loop.exec();
#if defined(AK_OS_TAU)
    if (!config.managed_peer.is_empty())
        Core::Process::terminate_immediately(status);
#endif
    return status;
}
