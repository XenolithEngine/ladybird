/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <Compositor/ConnectionFromPresentation.h>
#include <AK/ScopeGuard.h>
#include <LibGfx/Bitmap.h>
#include <Compositor/PaintingSurface.h>
#include <LibIPC/Transport.h>

#if defined(AK_OS_TAU)
#    include <libtau/module.hpp>
#endif

namespace Compositor {

ConnectionFromPresentation::ConnectionFromPresentation(NonnullOwnPtr<IPC::Transport> transport, NonnullRefPtr<CompositorState> compositor_state, RustFFI::FfiPresentationCapabilities const& capabilities)
    : IPC::ConnectionFromClient<CompositorPresentationClientEndpoint, CompositorPresentationServerEndpoint>(*this, move(transport), 1)
    , m_compositor_state(move(compositor_state))
{
    m_presentation_id = m_compositor_state->register_presentation(*this, capabilities);
}

ConnectionFromPresentation::~ConnectionFromPresentation()
{
    m_compositor_state->unregister_presentation(*this);
}

void ConnectionFromPresentation::die()
{
    auto protector = NonnullRefPtr { *this };
    m_compositor_state->unregister_presentation(*this);
    if (auto on_death = move(m_on_death))
        on_death();
}

bool ConnectionFromPresentation::is_bound_to(Web::CompositorContextId context_id) const
{
    return m_compositor_state->presentation_for_context(context_id) == this;
}

ErrorOr<OwnPtr<IPC::MessageBuffer>> ConnectionFromPresentation::handle_raw(IPC::RawMessage& message)
{
    auto outcome = m_compositor_state->handle_message_from_presentation(m_presentation_id, message);
    if (outcome.misbehavior.has_value())
        did_misbehave(outcome.misbehavior->characters());
    return nullptr;
}

Messages::CompositorPresentationServer::DrawExternalFrameResponse ConnectionFromPresentation::draw_external_frame(Web::CompositorContextId context_id, Compositing::ExternalFrameTarget target)
{
#if defined(AK_OS_TAU)
    auto const& content = target.content;
    if (!is_bound_to(context_id) || !target.generation || !target.serial
        || target.extent.is_empty() || content.is_empty() || content.x() < 0 || content.y() < 0
        || content.x() >= target.extent.width() || content.y() >= target.extent.height()
        || content.width() > target.extent.width() - content.x()
        || content.height() > target.extent.height() - content.y()
        || target.stride < u64(target.extent.width()) * 4 || (target.stride & 3))
        return false;

    auto slot = target.writer.tau_slot();
    auto bytes = u64(target.stride) * target.extent.height();
    constexpr auto unit = u64 { 1 } << TAU_OBJ_REGION_SMALL_BITS;
    auto units = ceil_div(bytes, unit);
    tau_cspace_identify_results identity {};
    constexpr auto writable = TAU_RIGHT_READ | TAU_RIGHT_WRITE;
    if (!slot || units >= TAU_OBJ_REGION_LARGE
        || tau::sys::cspaceIdentify(tau::module::info().cspace, slot, identity) != TAU_OK
        || identity.info.type != TAU_OBJ_REGION || identity.info.b || !identity.info.c
        || (identity.info.rights & ~TAU_RIGHT_HOST_MEMORY) != writable || identity.info.a != units * unit)
        return false;

    // DMA RAM has an uncached CPU mapping. Host apertures permit write-back.
    auto const attributes = identity.info.rights & TAU_RIGHT_HOST_MEMORY ? 1u : 0x11u;
    auto* pixels = static_cast<u8*>(tau::module::mapRegion(slot, units, attributes));
    if (!pixels)
        return false;
    ScopeGuard unmap = [&] { tau::module::dropRegion(pixels, units); };
    auto offset = size_t(content.y()) * target.stride + size_t(content.x()) * 4;
    auto bitmap = Gfx::Bitmap::create_wrapper(Gfx::BitmapFormat::BGRA8888, Gfx::AlphaType::Premultiplied,
        content.size(), target.stride, pixels + offset);
    if (bitmap.is_error())
        return false;

    auto surface = Gfx::PaintingSurface::wrap_bitmap(*bitmap.value());
    bool drawn = m_compositor_state->paint_external_frame(context_id, *surface);
    if (drawn)
        m_compositor_state->set_external_frame_mode(context_id, true);
    return drawn;
#else
    (void)context_id;
    (void)target;
    return false;
#endif
}

void ConnectionFromPresentation::disable_external_frames(Web::CompositorContextId context_id)
{
    if (is_bound_to(context_id))
        m_compositor_state->set_external_frame_mode(context_id, false);
}

void ConnectionFromPresentation::take_frame_snapshot(Web::CompositorContextId context_id, u64 request_id)
{
    Optional<Gfx::ShareableBitmap> snapshot;
    if (is_bound_to(context_id))
        snapshot = m_compositor_state->take_frame_snapshot(context_id);
    async_did_take_frame_snapshot(request_id, move(snapshot));
}

}
