/*
 * Copyright (c) 2018-2021, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2023, kleines Filmröllchen <filmroellchen@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/MemoryStream.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullOwnPtr.h>
#include <LibCore/Export.h>
#include <LibCore/Forward.h>
#include <LibCore/Handle.h>
#if defined(AK_OS_TAU)
#    include <LibCore/AnonymousBuffer.h>
#endif

namespace Core {

class CORE_API MappedFile : public FixedMemoryStream {
    AK_MAKE_NONCOPYABLE(MappedFile);
    AK_MAKE_NONMOVABLE(MappedFile);

public:
    static ErrorOr<NonnullOwnPtr<MappedFile>> map(StringView path, Mode mode = Mode::ReadOnly);
#if defined(AK_OS_TAU)
    static ErrorOr<NonnullOwnPtr<MappedFile>> map_from_tau_region(u32 slot, size_t size);
    // Packages can load immutable assets from Tau VFS, which cannot map regular files yet.
    static ErrorOr<NonnullOwnPtr<MappedFile>> snapshot_resource(StringView path);
#endif
    static ErrorOr<NonnullOwnPtr<MappedFile>> map_from_file(NonnullOwnPtr<Core::File>, StringView path);
    static ErrorOr<NonnullOwnPtr<MappedFile>> map_from_fd_and_close(int fd, StringView path, Mode mode = Mode::ReadOnly);
    static ErrorOr<NonnullOwnPtr<MappedFile>> map_from_fd_range_and_close(int fd, StringView path, off_t offset, size_t size, Mode mode = Mode::ReadOnly);
    static ErrorOr<NonnullOwnPtr<MappedFile>> map_from_handle(Handle, StringView path, Mode mode = Mode::ReadOnly);
    static ErrorOr<NonnullOwnPtr<MappedFile>> map_from_handle_range(Handle, StringView path, off_t offset, size_t size, Mode mode = Mode::ReadOnly);
    virtual ~MappedFile();

    // Non-stream APIs for using MappedFile as a simple POSIX API wrapper.
    void* data() { return m_data; }
    void const* data() const { return m_data; }
    ReadonlyBytes bytes() const LIFETIME_BOUND { return { m_data, m_size }; }

private:
    explicit MappedFile(void* mapping, size_t mapping_size, void* data, size_t size, Mode);

#if defined(AK_OS_TAU)
    explicit MappedFile(AnonymousBuffer const&);
    Optional<AnonymousBuffer> m_tau_region;
#endif
    void* m_mapping { nullptr };
    size_t m_mapping_size { 0 };
    void* m_data { nullptr };
    size_t m_size { 0 };
};

}
