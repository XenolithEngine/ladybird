/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! What a message carries besides its bytes: Mach port rights, Unix file descriptors or Windows handles.

#[cfg(unix)]
use std::os::fd::OwnedFd;

#[cfg(target_vendor = "apple")]
use crate::mach::{self, MachPort};

#[cfg(target_vendor = "apple")]
#[derive(Debug)]
pub struct Attachment {
    port: MachPort,
    disposition: u32,
}

#[cfg(target_vendor = "apple")]
impl Attachment {
    /// An attachment moving a right in a message, with the disposition the right is moved with.
    pub fn from_mach_port(port: MachPort, disposition: u32) -> Self {
        Self { port, disposition }
    }

    pub fn from_fd(fd: OwnedFd) -> std::io::Result<Self> {
        Ok(Self::from_mach_port(
            mach::file_port_from_fd(fd)?,
            mach::MACH_MSG_TYPE_MOVE_SEND,
        ))
    }

    pub fn into_fd(self) -> std::io::Result<OwnedFd> {
        mach::fd_from_file_port(self.port)
    }

    pub fn into_mach_port(self) -> (MachPort, u32) {
        (self.port, self.disposition)
    }
}

#[cfg(all(unix, not(any(target_vendor = "apple", target_os = "tau"))))]
#[derive(Debug)]
pub struct Attachment {
    fd: OwnedFd,
}

#[cfg(all(unix, not(any(target_vendor = "apple", target_os = "tau"))))]
impl Attachment {
    pub fn from_fd(fd: OwnedFd) -> std::io::Result<Self> {
        Ok(Self { fd })
    }

    pub fn into_fd(self) -> std::io::Result<OwnedFd> {
        Ok(self.fd)
    }

    pub fn as_fd(&self) -> std::os::fd::BorrowedFd<'_> {
        std::os::fd::AsFd::as_fd(&self.fd)
    }
}

#[cfg(all(unix, not(any(target_vendor = "apple", target_os = "tau"))))]
impl From<OwnedFd> for Attachment {
    fn from(fd: OwnedFd) -> Self {
        Self { fd }
    }
}

#[cfg(target_os = "tau")]
#[derive(Debug)]
pub enum Attachment {
    Descriptor(OwnedFd),
    Capability(TauCapability),
}

#[cfg(target_os = "tau")]
impl Attachment {
    pub fn from_fd(fd: OwnedFd) -> std::io::Result<Self> {
        Ok(Self::Descriptor(fd))
    }

    pub fn into_fd(self) -> std::io::Result<OwnedFd> {
        match self {
            Self::Descriptor(fd) => Ok(fd),
            Self::Capability(_) => Err(std::io::ErrorKind::InvalidInput.into()),
        }
    }
}

#[cfg(target_os = "tau")]
#[derive(Debug)]
pub struct TauCapability(u32);

#[cfg(target_os = "tau")]
#[allow(unsafe_code)]
impl TauCapability {
    /// The caller transfers ownership of a nonzero slot allocated by libtau.
    pub unsafe fn adopt(slot: u32) -> Self {
        assert_ne!(slot, 0);
        Self(slot)
    }

    pub fn try_clone_read_only(&self) -> std::io::Result<Self> {
        unsafe extern "C" {
            fn ipc_tau_copy_read_only_slot(slot: u32) -> u32;
        }
        // SAFETY: The borrowed capability remains open for the call.
        let slot = unsafe { ipc_tau_copy_read_only_slot(self.slot()) };
        if slot == 0 {
            return Err(std::io::ErrorKind::OutOfMemory.into());
        }
        Ok(Self(slot))
    }

    pub fn slot(&self) -> u32 {
        self.0
    }

    pub fn release(self) -> u32 {
        core::mem::ManuallyDrop::new(self).0
    }
}

#[cfg(target_os = "tau")]
#[allow(unsafe_code)]
impl Drop for TauCapability {
    fn drop(&mut self) {
        unsafe extern "C" {
            fn ipc_tau_drop_slot(slot: u32);
        }
        // SAFETY: adoption takes ownership of this slot, including its allocation.
        unsafe { ipc_tau_drop_slot(self.0) };
    }
}

#[cfg(windows)]
#[derive(Debug)]
pub struct Attachment {
    descriptor: crate::transport_windows::OwnedDescriptor,
}

#[cfg(windows)]
impl Attachment {
    pub fn from_descriptor(descriptor: crate::transport_windows::OwnedDescriptor) -> Self {
        Self { descriptor }
    }

    pub fn into_descriptor(self) -> crate::transport_windows::OwnedDescriptor {
        self.descriptor
    }

    pub(crate) fn into_raw(self) -> (i32, crate::transport_windows::DescriptorKind) {
        self.descriptor.into_raw()
    }
}
