/*
 * Copyright (c) 2021-2022, Andreas Kling <andreas@ladybird.org>
 * Copyright (c) 2021-2022, Kenneth Myhra <kennethmyhra@serenityos.org>
 * Copyright (c) 2021-2024, Sam Atkins <atkinssj@serenityos.org>
 * Copyright (c) 2022, Matthias Zimmerman <matthias291999@gmail.com>
 * Copyright (c) 2026, Gregory Bertilson <gregory@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ScopeGuard.h>
#include <LibCore/System.h>
#include <stdarg.h>
#include <unistd.h>

namespace Core::System {

ErrorOr<int> fcntl(int fd, int command, ...)
{
    va_list ap;
    va_start(ap, command);
    uintptr_t extra_arg = va_arg(ap, uintptr_t);
    int rc = ::fcntl(fd, command, extra_arg);
    va_end(ap);
    if (rc < 0)
        return Error::from_syscall("fcntl"sv, errno);
    return rc;
}

ErrorOr<void> close(int fd)
{
    if (::close(fd) < 0)
        return Error::from_syscall("close"sv, errno);
    return {};
}

ErrorOr<size_t> read(int fd, Bytes buffer)
{
    ssize_t rc;
    do {
        rc = ::read(fd, buffer.data(), buffer.size());
    } while (rc < 0 && errno == EINTR);
    if (rc < 0)
        return Error::from_syscall("read"sv, errno);
    return rc;
}

ErrorOr<size_t> write(int fd, ReadonlyBytes buffer)
{
    ssize_t rc;
    do {
        rc = ::write(fd, buffer.data(), buffer.size());
    } while (rc < 0 && errno == EINTR);
    if (rc < 0)
        return Error::from_syscall("write"sv, errno);
    return rc;
}

ErrorOr<int> dup(int source_fd)
{
    // A plain dup() clears close-on-exec, so a process that another thread spawns in the meantime would inherit the
    // duplicate. Descriptors that a child should have are passed with explicit file actions instead.
    int fd = ::fcntl(source_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return Error::from_syscall("dup"sv, errno);
    return fd;
}

static ErrorOr<Array<int, 2>> create_pipe(int flags)
{
    Array<int, 2> fds;

#if defined(__unix__) || defined(AK_OS_TAU)
    if (::pipe2(fds.data(), flags) < 0)
        return Error::from_syscall("pipe2"sv, errno);
#else
#    if defined(AK_OS_MACOS) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if (__builtin_available(macOS 27.0, *)) {
        if (::pipe2(fds.data(), flags) < 0)
            return Error::from_syscall("pipe2"sv, errno);
        return fds;
    }
#    endif

    if (::pipe(fds.data()) < 0)
        return Error::from_syscall("pipe2"sv, errno);

    // Ensure we don't leak the fds if any of the system calls below fail.
    AK::ArmedScopeGuard close_fds { [&]() {
        MUST(close(fds[0]));
        MUST(close(fds[1]));
    } };

    if ((flags & O_CLOEXEC) != 0) {
        TRY(fcntl(fds[0], F_SETFD, FD_CLOEXEC));
        TRY(fcntl(fds[1], F_SETFD, FD_CLOEXEC));
    }
    if ((flags & O_NONBLOCK) != 0) {
        TRY(fcntl(fds[0], F_SETFL, TRY(fcntl(fds[0], F_GETFL)) | O_NONBLOCK));
        TRY(fcntl(fds[1], F_SETFL, TRY(fcntl(fds[1], F_GETFL)) | O_NONBLOCK));
    }

    close_fds.disarm();
#endif

    return fds;
}

ErrorOr<Array<Handle, 2>> pipe2(int flags, PipeReadEnd)
{
    auto fds = TRY(create_pipe(flags));
    return Array<Handle, 2> { Handle::adopt(fds[0]), Handle::adopt(fds[1]) };
}

ErrorOr<int> poll(Span<struct pollfd> poll_fds, int timeout)
{
    for (auto& poll_fd : poll_fds)
        poll_fd.revents = 0;

    auto const rc = ::poll(poll_fds.data(), poll_fds.size(), timeout);
    if (rc < 0)
        return Error::from_syscall("poll"sv, errno);

    return rc;
}

}
