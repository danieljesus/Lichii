// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Common {

/// Gives the calling host thread a stack for its signal handlers (those with SA_ONSTACK) until it
/// ends, unless it already has one. Handlers run on the thread's own stack otherwise, which fails
/// where that stack is used up. Host threads each need their own; fibers use the one of the thread
/// they run on. Does nothing on Windows, macOS and OpenOrbis.
void InstallSignalStack();

} // namespace Common
