#pragma once

#include "x86_lift_runtime.hpp"

namespace pirates::x86 {

void x87_wait(GuestContext& ctx);
void x87_fld1(GuestContext& ctx);
void x87_fldz(GuestContext& ctx);
void x87_fld(GuestContext& ctx, unsigned source);
void x87_fld(GuestContext& ctx, Operand source);
void x87_fstp(GuestContext& ctx, unsigned destination);
void x87_fadd(GuestContext& ctx, unsigned destination, unsigned source);
void x87_fcom(GuestContext& ctx, unsigned source);
void x87_fcom(GuestContext& ctx, Operand source);
void x87_fcomp(GuestContext& ctx, unsigned source);
void x87_fcomp(GuestContext& ctx, Operand source);
void x87_fucom(GuestContext& ctx, unsigned source);
void x87_fnstsw(GuestContext& ctx, Operand destination);
void x87_fldcw(GuestContext& ctx, Operand source);
void x87_frndint(GuestContext& ctx);

} // namespace pirates::x86
