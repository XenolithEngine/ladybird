/*
 * Copyright (c) 2020, Sergey Bugaev <bugaevc@serenityos.org>
 * Copyright (c) 2021, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2023-2025, Tim Flynn <trflynn89@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibIPC/Attachment.h>
#include <LibIPC/Decoder.h>
#include <LibIPC/File.h>

#if defined(AK_OS_TAU)
#    include <libtau/caps.hpp>
#    include <libtau/module.hpp>
#endif

namespace IPC {

File File::adopt_file(NonnullOwnPtr<Core::File> file)
{
    return adopt_handle(file->leak_handle());
}

#if defined(AK_OS_WINDOWS)

File File::adopt_handle(Core::Handle handle)
{
    return File(Attachment::from_handle(move(handle)));
}

File File::adopt_socket(Core::SocketHandle socket)
{
    return File(Attachment::from_socket(move(socket)));
}

File File::adopt_fd(int fd)
{
    return adopt_handle(Core::Handle::adopt(fd < 0 ? nullptr : to_handle(fd)));
}

ErrorOr<File> File::clone_fd(int fd)
{
    auto borrowed = Core::Handle::adopt(fd < 0 ? nullptr : to_handle(fd));
    auto duplicate = borrowed.duplicate();
    (void)borrowed.release();
    return adopt_handle(TRY(move(duplicate)));
}

File File::adopt_attachment(Attachment attachment)
{
    return File(move(attachment));
}

File::File(Attachment attachment)
    : m_attachment(move(attachment))
{
}

File::File(File&& other)
    : m_attachment(move(other.m_attachment))
{
}

File& File::operator=(File&& other)
{
    if (this != &other)
        m_attachment = move(other.m_attachment);
    return *this;
}

File::~File() = default;

ErrorOr<File> File::clone() const
{
    return File(TRY(m_attachment.duplicate()));
}

int File::fd() const
{
    return m_attachment.is_valid() ? static_cast<int>(m_attachment.native()) : -1;
}

int File::take_fd() const
{
    if (!m_attachment.is_valid())
        return -1;
    return static_cast<int>(m_attachment.release_native());
}

Core::Handle File::take_handle() const
{
    return m_attachment.release_handle();
}

Core::SocketHandle File::take_socket() const
{
    return m_attachment.release_socket();
}

Attachment File::take_attachment() const
{
    return move(m_attachment);
}

template<>
ErrorOr<File> decode(Decoder& decoder)
{
    auto attachment = TRY(decoder.attachments().try_dequeue());
    if (!attachment.is_valid())
        return Error::from_string_literal("Failed to obtain a handle from attachment");
    return File::adopt_attachment(move(attachment));
}

#else

File File::adopt_handle(Core::Handle handle)
{
    return File(handle.release());
}

File File::adopt_socket(Core::SocketHandle socket)
{
    return File(socket.release());
}

File File::adopt_fd(int fd)
{
    return File(fd);
}

ErrorOr<File> File::clone_fd(int fd)
{
    int new_fd = TRY(Core::System::dup(fd));
    return File(new_fd);
}

File::File(int fd)
    : m_fd(fd)
{
}

File::File(File&& other)
    : m_fd(exchange(other.m_fd, -1))
#    if defined(AK_OS_TAU)
    , m_tau_region(move(other.m_tau_region))
    , m_tau_region_size(exchange(other.m_tau_region_size, 0))
#    endif
{
}

File& File::operator=(File&& other)
{
    if (this != &other) {
        if (m_fd != -1)
            (void)Core::System::close(m_fd);
        m_fd = exchange(other.m_fd, -1);
#    if defined(AK_OS_TAU)
        m_tau_region = move(other.m_tau_region);
        m_tau_region_size = exchange(other.m_tau_region_size, 0);
#    endif
    }
    return *this;
}

File::~File()
{
    if (m_fd != -1)
        (void)Core::System::close(m_fd);
}

#    if defined(AK_OS_TAU)
ErrorOr<File> File::adopt_read_only_tau_region(Attachment region, size_t size)
{
    tau_cspace_identify_results identity {};
    auto slot = region.tau_slot();
    constexpr auto unit = size_t { 1 } << TAU_OBJ_REGION_SMALL_BITS;
    if (!slot || !size
        || tau::sys::cspaceIdentify(tau::module::info().cspace, slot, identity) != TAU_OK
        || identity.info.type != TAU_OBJ_REGION || identity.info.b || identity.info.c
        || identity.info.rights != TAU_RIGHT_READ
        || identity.info.a / unit != (size / unit + (size % unit != 0)))
        return Error::from_string_literal("Expected a read-only Tau file Region");
    File file;
    file.m_tau_region = move(region);
    file.m_tau_region_size = size;
    return file;
}
#    endif

ErrorOr<File> File::clone() const
{
#    if defined(AK_OS_TAU)
    if (m_tau_region.tau_slot()) {
        auto clone = Attachment::from_tau_slot(tau::caps::copyOf(m_tau_region.tau_slot(), TAU_RIGHT_READ));
        return adopt_read_only_tau_region(move(clone), m_tau_region_size);
    }
#    endif
    return clone_fd(m_fd);
}

int File::fd() const
{
    return m_fd;
}

int File::take_fd() const
{
    return exchange(m_fd, -1);
}

Core::Handle File::take_handle() const
{
    return Core::Handle::adopt(take_fd());
}

Core::SocketHandle File::take_socket() const
{
    return Core::SocketHandle::adopt(take_fd());
}

template<>
ErrorOr<File> decode(Decoder& decoder)
{
    auto attachment = TRY(decoder.attachments().try_dequeue());
#    if defined(AK_OS_TAU)
    auto size = TRY(decoder.decode<u64>());
    if (attachment.tau_slot())
        return File::adopt_read_only_tau_region(move(attachment), size);
#    endif
    int fd = attachment.to_fd();
    if (fd < 0)
        return Error::from_string_literal("Failed to obtain fd from attachment");
    TRY(Core::System::set_close_on_exec(fd, true));
    return File::adopt_fd(fd);
}

#endif

}
