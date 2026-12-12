// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <cstdlib>
#include <cstring>

#include "common/assert.h"

#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/constant_pool.h"

namespace Dynarmic::Backend::X64 {

ConstantPool::ConstantPool(BlockOfCode& code, size_t size)
    : insertion_point(0)
{
    code.EnsureMemoryCommitted(align_size + size);
    code.int3();
    code.align(align_size);
    pool = std::span<ConstantT>(reinterpret_cast<ConstantT*>(code.AllocateFromCodeSpace(size)), size / align_size);
}

Xbyak::Address ConstantPool::GetConstant(BlockOfCode& code, const Xbyak::AddressFrame& frame, u64 lower, u64 upper) {
    const auto constant = ConstantT(lower, upper);
    auto it = constant_info.find(constant);
    if (it == constant_info.end()) {
        // The pool is a fixed-size region inside the code cache, immediately before generated code.
        // Writing past it is not a stale value: it overwrites instructions the guest is running.
        // ASSERT is compiled out of release builds, so fail closed instead of corrupting code.
        ASSERT(insertion_point < pool.size());
        if (insertion_point >= pool.size()) {
            std::abort();
        }
        ConstantT& target_constant = pool[insertion_point];
        target_constant = constant;
        it = constant_info.insert({constant, &target_constant}).first;
        ++insertion_point;
    }
    return frame[code.rip + it->second];
}

void ConstantPool::Clear() {
    // Keep only the prelude's constants: their code is still reachable and still refers to these
    // slots. Everything above prelude_end belonged to blocks the caller just threw away.
    constant_info.clear();
    insertion_point = prelude_end;
    for (std::size_t slot = 0; slot < prelude_end; slot++) {
        constant_info.insert({pool[slot], &pool[slot]});
    }
}

}  // namespace Dynarmic::Backend::X64
