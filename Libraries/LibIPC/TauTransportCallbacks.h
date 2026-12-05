/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Span.h>

namespace IPC {

extern "C" int ipc_tau_send(u32 endpoint, ReadonlyBytes, ReadonlySpan<u32> attachments);
extern "C" void ipc_tau_send_close(u32 endpoint);
extern "C" u32 ipc_tau_copy_read_only_slot(u32 slot);
extern "C" void ipc_tau_drop_slot(u32 slot);

}
