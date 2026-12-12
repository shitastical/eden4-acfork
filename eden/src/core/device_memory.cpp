// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/device_memory.h"
#include "hle/kernel/board/nintendo/nx/k_system_control.h"

namespace Core {

#if defined(__OPENORBIS__)
// Fastmem on the console is a 16 GiB virtual-address reservation holding an alias of the guest's
// existing direct-memory pages. This is address space, not physical memory: only the pages the
// guest actually maps are backed, and the rest of the arena stays a guard hole. The JIT indexes
// it by guest virtual address, so mappings above 16 GiB keep using the software page table.
constexpr size_t VirtualReserveSize = 1ULL << 34;
#elif defined(HAS_NCE)
constexpr size_t VirtualReserveSize = 1ULL << 38;
#else
constexpr size_t VirtualReserveSize = 1ULL << 39;
#endif

DeviceMemory::DeviceMemory()
    : buffer{Kernel::Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize(),
             VirtualReserveSize} {}

DeviceMemory::~DeviceMemory() = default;

} // namespace Core
