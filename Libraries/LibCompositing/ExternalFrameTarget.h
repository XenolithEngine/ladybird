/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <LibGfx/Rect.h>
#include <LibIPC/Decoder.h>
#include <LibIPC/Encoder.h>

namespace Compositing {

struct ExternalFrameTarget {
    Gfx::IntSize extent;
    Gfx::IntRect content;
    u32 stride { 0 };
    u32 generation { 0 };
    u64 serial { 0 };
    mutable IPC::Attachment writer;
};

}

namespace IPC {

template<>
inline ErrorOr<void> encode(Encoder& encoder, Compositing::ExternalFrameTarget const& target)
{
#if defined(AK_OS_TAU)
    TRY(encoder.encode(target.extent));
    TRY(encoder.encode(target.content));
    TRY(encoder.encode(target.stride));
    TRY(encoder.encode(target.generation));
    TRY(encoder.encode(target.serial));
    if (!target.writer.tau_slot())
        return Error::from_errno(EBADF);
    return encoder.append_attachment(move(target.writer));
#else
    (void)encoder;
    (void)target;
    return Error::from_errno(ENOTSUP);
#endif
}

template<>
inline ErrorOr<Compositing::ExternalFrameTarget> decode(Decoder& decoder)
{
#if defined(AK_OS_TAU)
    auto extent = TRY(decoder.decode<Gfx::IntSize>());
    auto content = TRY(decoder.decode<Gfx::IntRect>());
    auto stride = TRY(decoder.decode<u32>());
    auto generation = TRY(decoder.decode<u32>());
    auto serial = TRY(decoder.decode<u64>());
    auto writer = TRY(decoder.attachments().try_dequeue());
    return Compositing::ExternalFrameTarget { extent, content, stride, generation, serial, move(writer) };
#else
    (void)decoder;
    return Error::from_errno(ENOTSUP);
#endif
}

}
