/*
 * Copyright (c) 2018-2021, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2023, kleines Filmröllchen <filmroellchen@serenityos.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/Checked.h>
#include <AK/ScopeGuard.h>
#include <LibCore/File.h>
#include <LibCore/MappedFile.h>
#include <LibCore/System.h>
#include <sys/mman.h>
#if defined(AK_OS_TAU)
#    include <LibCore/AnonymousBuffer.h>
#    include <unistd.h>
#endif

namespace Core {

ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map(StringView path, Mode mode)
{
    auto const file_mode = mode == Mode::ReadOnly ? O_RDONLY : O_RDWR;
    auto fd = TRY(Core::System::open(path, file_mode | O_CLOEXEC, 0));
    return map_from_fd_and_close(fd, path, mode);
}

#if defined(AK_OS_TAU)
ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::snapshot_resource(StringView path)
{
    auto fd = TRY(System::open(path, O_RDONLY | O_CLOEXEC, 0));
    ScopeGuard close = [fd] { (void)System::close(fd); };
    auto stat = TRY(System::fstat(fd));
    if (!S_ISREG(stat.st_mode) || stat.st_size < 0 || !AK::is_within_range<size_t>(stat.st_size))
        return Error::from_errno(EINVAL);
    auto size = static_cast<size_t>(stat.st_size);
    if (!size)
        return adopt_own(*new MappedFile(nullptr, 0, nullptr, 0, Mode::ReadOnly));

    auto* mapping = TRY(System::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, 0, path));
    ArmedScopeGuard unmap = [mapping, size] { (void)System::munmap(mapping, size); };
    auto* data = static_cast<u8*>(mapping);
    for (size_t offset = 0; offset < size;) {
        auto count = ::pread(fd, data + offset, min(size - offset, 1024uz * 1024), static_cast<off_t>(offset));
        if (count < 0) {
            if (errno == EINTR)
                continue;
            return Error::from_syscall("pread"sv, errno);
        }
        if (!count)
            return Error::from_errno(EIO);
        offset += static_cast<size_t>(count);
    }
    if (::mprotect(mapping, size, PROT_READ) < 0)
        return Error::from_syscall("mprotect"sv, errno);
    unmap.disarm();
    return adopt_own(*new MappedFile(mapping, size, mapping, size, Mode::ReadOnly));
}
#endif

ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map_from_file(NonnullOwnPtr<Core::File> stream, StringView path)
{
    return map_from_fd_and_close(stream->leak_fd(), path);
}

ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map_from_handle(Handle handle, StringView path, Mode mode)
{
    return map_from_fd_and_close(handle.release(), path, mode);
}

ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map_from_handle_range(Handle handle, StringView path, off_t offset, size_t size, Mode mode)
{
    return map_from_fd_range_and_close(handle.release(), path, offset, size, mode);
}

ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map_from_fd_and_close(int fd, [[maybe_unused]] StringView path, Mode mode)
{
    ArmedScopeGuard fd_close_guard = [fd] {
        (void)System::close(fd);
    };

    auto stat = TRY(Core::System::fstat(fd));
    if (stat.st_size < 0)
        return Error::from_errno(EINVAL);

    fd_close_guard.disarm();
    return map_from_fd_range_and_close(fd, path, 0, static_cast<size_t>(stat.st_size), mode);
}

ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map_from_fd_range_and_close(int fd, [[maybe_unused]] StringView path, off_t offset, size_t size, Mode mode)
{
    ScopeGuard fd_close_guard = [fd] {
        (void)System::close(fd);
    };

    if (offset < 0 || !AK::is_within_range<size_t>(offset))
        return Error::from_errno(EINVAL);

    auto stat = TRY(Core::System::fstat(fd));
    if (stat.st_size < 0 || !AK::is_within_range<size_t>(stat.st_size))
        return Error::from_errno(EINVAL);

    auto file_size = static_cast<size_t>(stat.st_size);
    auto requested_offset = static_cast<size_t>(offset);
    if (requested_offset > file_size || size > file_size - requested_offset)
        return Error::from_errno(EINVAL);

    int protection;
    int flags;
    switch (mode) {
    case Mode::ReadOnly:
        protection = PROT_READ;
        flags = MAP_SHARED;
        break;
    case Mode::ReadWrite:
        protection = PROT_READ | PROT_WRITE;
        // Don't map a read-write mapping shared as a precaution.
        flags = MAP_PRIVATE;
        break;
    }

    if (size == 0)
        return adopt_own(*new MappedFile(nullptr, 0, nullptr, 0, mode));

    auto page_aligned_offset = align_down_to(requested_offset, PAGE_SIZE);
    auto offset_in_mapping = requested_offset - page_aligned_offset;

    Checked<size_t> mapping_size = offset_in_mapping;
    mapping_size += size;
    if (mapping_size.has_overflow())
        return Error::from_errno(EOVERFLOW);

    auto* mapping = TRY(Core::System::mmap(nullptr, mapping_size.value(), protection, flags, fd, page_aligned_offset, 0, path));
    auto* data = reinterpret_cast<u8*>(mapping) + offset_in_mapping;

    return adopt_own(*new MappedFile(mapping, mapping_size.value(), data, size, mode));
}

MappedFile::MappedFile(void* mapping, size_t mapping_size, void* data, size_t size, Mode mode)
    : FixedMemoryStream(Bytes { data, size }, mode)
    , m_mapping(mapping)
    , m_mapping_size(mapping_size)
    , m_data(data)
    , m_size(size)
{
}

#if defined(AK_OS_TAU)
ErrorOr<NonnullOwnPtr<MappedFile>> MappedFile::map_from_tau_region(u32 slot, size_t size)
{
    auto region = TRY(AnonymousBuffer::adopt_tau_region(slot, size));
    return adopt_own(*new MappedFile(region));
}

MappedFile::MappedFile(AnonymousBuffer const& region)
    : FixedMemoryStream(region.bytes())
    , m_tau_region(region)
    , m_data(const_cast<u8*>(region.bytes().data()))
    , m_size(region.size())
{
}
#endif

MappedFile::~MappedFile()
{
    if (!m_mapping)
        return;

    auto res = Core::System::munmap(m_mapping, m_mapping_size);
    if (res.is_error())
        dbgln("Failed to unmap MappedFile (@ {:p}): {}", m_mapping, res.error());
}

}
