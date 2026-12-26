// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include "common/abi.h"
namespace Libs::Fiber {
struct FiberObject;
struct FiberOptParam;
using GuestFiberEntry = KYTY_SYSV_ABI void (*)(uint64_t,uint64_t);
// Stored addresses are guest VA bits, never projected host pointers.
struct GuestFiberObject {
 uint32_t magic_start,state;
 uint64_t entry,arg_on_initialize,addr_context,size_context;
 char name[32];
 uint64_t context;
 uint32_t flags,padding;
 uint64_t context_start,context_end,saved_context[10],arg_on_run,arg_on_return;
 uint8_t context_valid,reserved[3];
 uint32_t magic_end;
};
static_assert(sizeof(GuestFiberObject)==208 && alignof(GuestFiberObject)==8);
static_assert(offsetof(GuestFiberObject,magic_start)==0 && offsetof(GuestFiberObject,state)==4 && offsetof(GuestFiberObject,entry)==8 && offsetof(GuestFiberObject,arg_on_initialize)==16);
static_assert(offsetof(GuestFiberObject,addr_context)==24 && offsetof(GuestFiberObject,size_context)==32 && offsetof(GuestFiberObject,name)==40 && offsetof(GuestFiberObject,context)==72);
static_assert(offsetof(GuestFiberObject,flags)==80 && offsetof(GuestFiberObject,padding)==84 && offsetof(GuestFiberObject,context_start)==88 && offsetof(GuestFiberObject,context_end)==96);
static_assert(offsetof(GuestFiberObject,saved_context)==104 && offsetof(GuestFiberObject,arg_on_run)==184 && offsetof(GuestFiberObject,arg_on_return)==192 && offsetof(GuestFiberObject,context_valid)==200 && offsetof(GuestFiberObject,magic_end)==204);
extern thread_local bool fex_active_context;
bool HasActiveContext();
#if defined(KYTY_FEX_TEST_HOOKS)
unsigned NativeInitCalls();
void SetActiveContextForTest(bool active);
#endif
}
