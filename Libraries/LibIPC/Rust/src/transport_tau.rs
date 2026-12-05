/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#![allow(unsafe_code)]

use std::fs::File;
use std::io;
use std::os::fd::OwnedFd;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, Ordering};

use crate::attachment::{Attachment, TauCapability};
use crate::receive_queue::{PayloadBytes, ReceivedMessage};
use crate::transport::{Inbox, IncomingMessageObserver, MonotonicDeadline, OutgoingPayload, lock};

unsafe extern "C" {
    fn ipc_tau_send(endpoint: u32, bytes: ak::Span<'_, u8>, slots: ak::Span<'_, u32>) -> i32;
    fn ipc_tau_send_close(endpoint: u32);
}

/// The Tau service supplies its receive dispatcher. A native send completes when that dispatcher accepts it.
pub struct TransportTau {
    endpoint: Mutex<Option<TauCapability>>,
    paired: bool,
    closed: AtomicBool,
    inbox: Inbox<()>,
}

impl TransportTau {
    pub(crate) fn new(endpoint: TauCapability, pipe: OwnedFd, paired: bool) -> Self {
        Self {
            endpoint: Mutex::new(Some(endpoint)),
            paired,
            closed: AtomicBool::new(false),
            inbox: Inbox::new(Some(File::from(pipe))),
        }
    }

    pub(crate) fn deliver(&self, bytes: &[u8], attachments: Vec<Attachment>) {
        self.inbox.notify_incoming_message_observer([bytes]);
        self.inbox.deliver(
            [ReceivedMessage {
                bytes: PayloadBytes::Inline(bytes.to_vec()),
                attachments,
            }],
            |_| {},
        );
    }

    pub(crate) fn peer_closed(&self) {
        self.inbox.mark_peer_eof();
    }

    pub(crate) fn post_message_with_any_number_of_attachments(
        &self,
        payload: OutgoingPayload<'_>,
        attachments: Vec<Attachment>,
    ) -> io::Result<()> {
        let slots = attachments
            .iter()
            .map(|attachment| match attachment {
                Attachment::Capability(capability) => Ok(capability.slot()),
                Attachment::Descriptor(_) => Err(io::Error::from(io::ErrorKind::Unsupported)),
            })
            .collect::<io::Result<Vec<_>>>()?;
        let mut endpoint = lock(&self.endpoint);
        let capability = endpoint
            .as_ref()
            .filter(|_| !self.inbox.peer_eof())
            .ok_or(io::ErrorKind::BrokenPipe)?;
        // SAFETY: The endpoint, bytes, and attachment slots remain owned through the native call.
        let status = unsafe { ipc_tau_send(capability.slot(), ak::Span::new(payload.bytes()), ak::Span::new(&slots)) };
        if status == libc::EPIPE {
            endpoint.take();
            self.closed.store(true, Ordering::Release);
            drop(endpoint);
            self.peer_closed();
        }
        if status == 0 {
            Ok(())
        } else {
            Err(io::Error::from_raw_os_error(status))
        }
    }

    pub(crate) fn take_incoming(&self) -> (Vec<ReceivedMessage>, bool) {
        self.inbox.take_incoming()
    }

    pub(crate) fn wait_until_readable(&self, deadline: Option<MonotonicDeadline>) {
        self.inbox.wait_until_readable(deadline);
    }

    pub(crate) fn interrupt_wait_until_readable(&self) {
        self.inbox.interrupt_wait_until_readable();
    }

    pub(crate) fn flush(&self) {
        drop(lock(&self.endpoint));
    }

    pub(crate) fn wait_until_incoming_is_current(&self) {
        // The receive dispatcher publishes each message before acknowledging it to the sender.
    }

    pub(crate) fn is_open(&self) -> bool {
        !self.inbox.peer_eof() && !self.closed.load(Ordering::Acquire)
    }

    pub(crate) fn close(&self) {
        let endpoint = lock(&self.endpoint).take();
        self.closed.store(true, Ordering::Release);
        self.inbox.end_local_io();
        if let Some(endpoint) = endpoint.filter(|_| !self.paired && !self.inbox.peer_eof()) {
            // SAFETY: The endpoint remains owned through the native send.
            unsafe { ipc_tau_send_close(endpoint.slot()) };
        }
    }

    pub(crate) fn close_after_sending_all_pending_messages(&self) {
        self.close();
    }

    pub(crate) fn acknowledge_read_notification(&self) {
        self.inbox.acknowledge_read_notification();
    }

    pub(crate) fn schedule_read_notification_if_readable(&self) {
        self.inbox.schedule_read_notification_if_readable();
    }

    pub(crate) fn set_incoming_message_observer(
        &self,
        observer: Option<IncomingMessageObserver>,
    ) -> Option<IncomingMessageObserver> {
        self.inbox.set_incoming_message_observer(observer)
    }
}
