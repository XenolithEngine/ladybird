/*
 * Copyright (c) 2021, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ScopeGuard.h>
#include <AK/Try.h>
#include <LibCore/AnonymousBuffer.h>
#include <LibCore/System.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(AK_OS_MACOS)
#    include <mach/mach.h>
#    include <mach/mach_vm.h>
#endif

#if defined(AK_OS_TAU)
#    include <libtau/caps.hpp>
#    include <libtau/module.hpp>
#    include <libtau/root.hpp>
#endif

namespace Core {

#if defined(AK_OS_TAU)
static constexpr size_t tau_region_unit = size_t { 1 } << TAU_OBJ_REGION_SMALL_BITS;

ErrorOr<NonnullRefPtr<AnonymousBufferImpl>> AnonymousBufferImpl::adopt_tau_region(u32 slot, size_t size)
{
    ScopeGuard release_slot = [&] { tau::caps::drop(slot); };
    auto units = size / tau_region_unit + (size % tau_region_unit != 0);
    tau_cspace_identify_results identity {};
    if (!slot || !units || units >= TAU_OBJ_REGION_LARGE
        || tau::sys::cspaceIdentify(tau::module::info().cspace, slot, identity) != TAU_OK
        || identity.info.type != TAU_OBJ_REGION || identity.info.b || identity.info.c
        || !(identity.info.rights & TAU_RIGHT_READ)
        || identity.info.a / tau_region_unit != units)
        return Error::from_string_literal("Invalid Tau anonymous Region");
    auto impl = TRY(adopt_nonnull_ref_or_enomem(new (nothrow) AnonymousBufferImpl({}, size, nullptr)));
    auto* data = tau::module::mapRegion(slot, units, (identity.info.rights & TAU_RIGHT_WRITE) ? 1 : 0);
    if (!data)
        return Error::from_string_literal("Could not map Tau anonymous Region");
    impl->m_data = data;
    impl->m_tau_region = exchange(slot, 0u);
    impl->m_tau_units = units;
    return impl;
}

ErrorOr<AnonymousBuffer> AnonymousBuffer::adopt_tau_region(u32 slot, size_t size)
{
    return AnonymousBuffer(TRY(AnonymousBufferImpl::adopt_tau_region(slot, size)));
}

ErrorOr<u32> AnonymousBuffer::export_read_only_tau_region() const
{
    if (!m_impl || !m_impl->tau_region())
        return Error::from_string_literal("No Tau Region to share");
    auto reader = tau::caps::copyOf(m_impl->tau_region(), TAU_RIGHT_READ);
    if (!reader)
        return Error::from_string_literal("Could not derive a read-only Tau Region");
    return reader;
}
#endif

ErrorOr<AnonymousBuffer> AnonymousBuffer::create_with_size(size_t size)
{
#if defined(AK_OS_TAU)
    if (size) {
        auto units = size / tau_region_unit + (size % tau_region_unit != 0);
        if (units >= TAU_OBJ_REGION_LARGE)
            return Error::from_string_literal("Tau anonymous Region size is out of bounds");
        i32 status = TAU_OK;
        auto slot = tau::root::regionAlloc(units, status);
        if (!slot)
            return Error::from_string_literal("Tau root refused anonymous Region allocation");
        return adopt_tau_region(slot, size);
    }
    return create_from_handle({}, 0);
#else
    auto fd = TRY(Core::System::anon_create(size, O_CLOEXEC, Core::System::AllowSealing::Yes));
    return create_from_anon_fd(fd, size);
#endif
}

ErrorOr<AnonymousBuffer> AnonymousBuffer::create_from_handle(Handle handle, size_t size)
{
    auto impl = TRY(AnonymousBufferImpl::create(move(handle), size));
    return AnonymousBuffer(move(impl));
}

ErrorOr<AnonymousBuffer> AnonymousBuffer::create_from_anon_fd(int fd, size_t size)
{
    return create_from_handle(Handle::adopt(fd), size);
}

ErrorOr<AnonymousBuffer> AnonymousBuffer::snapshot() const
{
    return snapshot(0, size());
}

ErrorOr<AnonymousBuffer> AnonymousBuffer::snapshot(size_t offset, size_t size) const
{
    if (!is_valid())
        return Error::from_string_literal("Cannot snapshot an invalid anonymous buffer");

    if (offset > this->size() || size > this->size() - offset)
        return Error::from_string_literal("Anonymous buffer snapshot range is out of bounds");

    bool is_size_sealed = false;
#if defined(AK_OS_TAU)
    is_size_sealed = m_impl->tau_region() != 0;
#endif

#if defined(F_ADD_SEALS) && defined(F_GET_SEALS) && defined(F_SEAL_GROW) && defined(F_SEAL_SHRINK) && defined(F_SEAL_SEAL)
    static constexpr auto REQUIRED_SEALS = F_SEAL_GROW | F_SEAL_SHRINK;

    auto seals = TRY(Core::System::fcntl(fd(), F_GET_SEALS, static_cast<uintptr_t>(0)));

    if ((seals & REQUIRED_SEALS) != REQUIRED_SEALS && !(seals & F_SEAL_SEAL)) {
        TRY(Core::System::fcntl(fd(), F_ADD_SEALS, REQUIRED_SEALS));
        seals |= REQUIRED_SEALS;
    }

    is_size_sealed = (seals & REQUIRED_SEALS) == REQUIRED_SEALS;
#endif

    TRY(validate_backing_size());

    auto copy = TRY(create_with_size(size));
    if (size == 0)
        return copy;

    if (is_size_sealed) {
        bytes().slice(offset, size).copy_to({ copy.data<u8>(), copy.size() });
        return copy;
    }

#if defined(AK_OS_MACOS)
    // POSIX shared memory descriptors reject pread() on macOS. Copy through Mach so a concurrent truncation is reported
    // as an error instead of raising SIGBUS while reading the mapping directly.
    mach_vm_size_t copied_size = 0;

    auto result = mach_vm_read_overwrite(mach_task_self(),
        reinterpret_cast<mach_vm_address_t>(data<u8>() + offset), size,
        reinterpret_cast<mach_vm_address_t>(copy.data<void>()), &copied_size);

    if (result != KERN_SUCCESS || copied_size != size)
        return Error::from_string_literal("Failed to snapshot anonymous buffer");
#else
    // Unlike bytes().copy_to(), pread() reports a concurrent truncation as a short read instead of raising SIGBUS
    // while reading the unsealed mapping.
    size_t copied_size = 0;

    while (copied_size < size) {
        auto bytes_read = ::pread(fd(), copy.data<u8>() + copied_size, size - copied_size, static_cast<off_t>(offset + copied_size));
        if (bytes_read < 0) {
            if (errno == EINTR)
                continue;
            return Error::from_errno(errno);
        }

        if (bytes_read == 0)
            return Error::from_string_literal("Anonymous buffer was truncated while being snapshotted");
        copied_size += static_cast<size_t>(bytes_read);
    }
#endif

    return copy;
}

ErrorOr<void> AnonymousBuffer::validate_backing_size() const
{
    if (!is_valid())
        return Error::from_string_literal("Cannot validate the backing store of an invalid anonymous buffer");

#if defined(AK_OS_LINUX)
    // Sealed first, or the holder could shrink it after the check.
    auto seals = TRY(Core::System::fcntl(fd(), F_GET_SEALS, static_cast<uintptr_t>(0)));
    if (!(seals & F_SEAL_SHRINK))
        TRY(Core::System::fcntl(fd(), F_ADD_SEALS, F_SEAL_SHRINK));
#endif

#if defined(AK_OS_TAU)
    if (m_impl->tau_region() || !size())
        return {};
    struct stat file_status {};
    if (::fstat(fd(), &file_status) < 0)
        return Error::from_errno(errno);
#else
    auto file_status = TRY(Core::System::fstat(fd()));
#endif
    if (file_status.st_size < 0 || static_cast<u64>(file_status.st_size) < size())
        return Error::from_string_literal("Anonymous buffer is smaller than its claimed size");
    return {};
}

void AnonymousBuffer::populate_for_reading() const
{
    if (!is_valid() || size() == 0)
        return;
#if defined(AK_OS_TAU)
    if (m_impl->tau_region())
        return;
#endif
    auto* data = const_cast<void*>(m_impl->data());
#if defined(AK_OS_LINUX) && defined(MADV_POPULATE_READ)
    // Kernels before 5.14 refuse this advice.
    (void)madvise(data, size(), MADV_POPULATE_READ);
#else
    (void)madvise(data, size(), MADV_WILLNEED);
#endif
}

ErrorOr<NonnullRefPtr<AnonymousBufferImpl>> AnonymousBufferImpl::create(Handle handle, size_t size)
{
    void* data = nullptr;
    // POSIX mmap rejects a zero length with EINVAL, so leave m_data null for zero-size buffers.
    if (size > 0) {
        data = mmap(nullptr, round_up_to_power_of_two(size, PAGE_SIZE), PROT_READ | PROT_WRITE, MAP_SHARED, handle.fd(), 0);
        if (data == MAP_FAILED)
            return Error::from_errno(errno);
    }
    auto impl_or_error = AK::adopt_nonnull_ref_or_enomem(new (nothrow) AnonymousBufferImpl(move(handle), size, data));
    if (impl_or_error.is_error()) {
        if (data != nullptr)
            munmap(data, round_up_to_power_of_two(size, PAGE_SIZE));
    }
    return impl_or_error;
}

AnonymousBufferImpl::~AnonymousBufferImpl()
{
#if defined(AK_OS_TAU)
    if (m_tau_region) {
        tau::module::dropRegion(m_data, m_tau_units);
        tau::caps::drop(m_tau_region);
        return;
    }
#endif
    if (m_handle.is_valid()) {
        auto rc = close(m_handle.release());
        VERIFY(rc == 0);
    }
    if (m_data) {
        auto rc = munmap(m_data, round_up_to_power_of_two(m_size, PAGE_SIZE));
        VERIFY(rc == 0);
    }
}

AnonymousBufferImpl::AnonymousBufferImpl(Handle handle, size_t size, void* data)
    : m_handle(move(handle))
    , m_size(size)
    , m_data(data)
{
}

}
