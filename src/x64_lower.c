// Lowering: tg IR -> x86-64 machine code.
//
// Registers come from tg_alloc_regs (regalloc.c). An interval takes rsi, rdi, r8, r9 or
// xmm4-xmm15 when no call happens in it, rbx or r12-r15 otherwise. On Win64 rsi, rdi and
// xmm6-xmm15 are callee saved too, a float interval with a call in it takes one of the latter.
// The rest live in 8 byte stack slots. A constant with one definition is materialized at each
// use, or becomes the instruction's immediate. A compare whose only use is the next branch,
// select or test against zero only sets the flags.
//
// The scratch registers are rax, rcx, rdx, r10 and r11 (r11 for addresses), and xmm0-xmm3.
// Copies and sets of a size known at run time call small helpers that only write scratch registers.
//
// Frame:
//   [rbp+16 ...]  incoming stack arguments
//   [rbp+8]       return address
//   [rbp]         saved rbp
//   [rbp-N ...]   saved callee saved registers, vreg slots, then locals
//   [rsp ...]     outgoing stack arguments
// Win64 pushes its callee saved registers above rbp instead, see x64_win64.c.

// Finds or adds the module symbol `name`, returns its index. Defined by module.c, later in
// the unity build.
TG_INTERNAL i32 tg_symbol(tgModule *m, tgString name);

enum {
	X64_F0 = 0, // float scratch registers
	X64_F1 = 1,
	X64_F2 = 2,
	X64_F3 = 3,
};

// Fixed size copies up to this size are inline loads and stores.
enum { X64_INLINE_COPY = 64 };

typedef struct x64Fixup { i64 at; i32 block; } x64Fixup;
TG_ARRAY(x64FixupArray, x64Fixup);

// O2: what an integer add, a small shift, a multiply by 3, 5 or 9 or a Lea computes, as the
// address [b + x*s + d]: b 0 is no base (a shift alone, which nothing encodes), s 0 no index.
typedef struct x64Amode {
	u32  b, x;
	i32  d;
	u8   s;
	bool ok;
	bool lea;   // operands are folded into it, or it is a multiply: the instruction is one lea
	u32  inner; // an add of a constant below a shift, folded once the shift is
} x64Amode;
TG_ARRAY(x64AmodeArray, x64Amode);
TG_ARRAY(x64InstrPtrArray, tgInstr const *);

typedef struct x64Lower {
	tgProc *     p;
	tgLowerOut * out;
	tgAsm        a;
	tgI32Array   slot;     // vreg -> rbp offset (negative), when it has no register
	tgI32Array   uses;     // vreg -> number of reads
	tgI8Array    reg;      // vreg -> the register holding it for its whole life, or TG_NOREG
	tgBytes      is_const; // vreg -> defined once by an IConst, materialized at its uses
	tgI64Array   cval;
	tgBytes      in_block; // vreg -> defined once, and only read later in the same block
	tgI8Array    local_reg;
	tgBytes      remat;    // vreg -> defined once as a frame address, computed at each use from rmem
	tgMemArray   rmem;
	tgBytes      zx;       // vreg -> n when its register is known zero above its low n bytes, else 0
	u32          used_x;   // the gprs tg_alloc_regs handed out
	i32          frame_size;
	i32          max_call_stack;
	x64FixupArray fixups;
	i64          proc_start;

	u8           saved[8];      // callee saved gprs the prologue saves, beyond rbp and Win64's rsi and rdi
	i32          saved_count;
	i32          save_offset[8]; // SysV: their rbp offsets
	i32          incoming_base;  // rbp offset of the incoming stack arguments
	u8           saved_v[10];    // Win64: callee saved xmm registers the prologue saves
	i32          saved_v_count;
	i32          win_area;       // Win64: bytes between rbp and the pushes, the pad and the xmm saves

	i32          next_block;  // the block placed right after the current branch, or -1
	bool         fuse;        // the current compare only sets the flags for the next instruction
	u32          flags_vreg;  // the compare result the flags hold
	x64CC        flags_cc;
	tgLowerStored stored;

	// O2, see x64_fold_proc
	bool         o2;
	bool         keep_flags; // the flags are live inside the current instruction
	bool         no_frame;   // see x64_can_skip_frame
	tgBytes      fold;       // vreg -> its instruction emits nothing, the one reading it computes it
	x64InstrPtrArray def;    // vreg -> the instruction defining it, for the folded ones
	x64AmodeArray am;        // vreg -> its value as an address, when ok
	tgI32Array   thread;     // block -> where a jump to it ends up, see x64_thread_jumps; empty without O2
} x64Lower;

// Defined by x64_win64.c, later in the unity build.
TG_INTERNAL void    x64_win64_prologue(x64Lower *L, tgProcDebug *dbg);
TG_INTERNAL void    x64_win64_epilogue(x64Lower *L);
TG_INTERNAL x64Opnd x64_win64_tls_opnd(x64Lower *L, tgMem m, u8 scratch);
TG_INTERNAL x64Opnd x64_win64_import_opnd(x64Lower *L, tgMem m, u8 scratch);

// The hardware number of a gpr to its DWARF number.
TG_INTERNAL u8 x64_dwarf_reg(u8 r) {
	static u8 const map[16] = {0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15};
	return map[r & 15];
}

// Whether the lowering of `in` calls something or writes registers that intervals take.
TG_INTERNAL bool x64_clobbers(tgInstr const *in) {
	switch (in->op) {
	case tgOp_Call:
	case tgOp_Ret:
	case tgOp_Syscall:
	case tgOp_TlsAddr:
		return true;
	}
	return false;
}

typedef struct x64RegTarget {
	u32 caller_x, caller_v;
	bool o2;
} x64RegTarget;

TG_INTERNAL bool x64_target_clobbers(void *ctx, tgInstr const *in) {
	// a return writes only rax, rdx, xmm0, xmm1 and scratch registers, which no interval takes
	if (((x64RegTarget const *)ctx)->o2 && in->op == tgOp_Ret) return false;
	return x64_clobbers(in);
}

// The ops whose lowering reads every operand, also through what x64_fold_proc folds into it,
// before it writes the result's register. Sub, FSub, FDiv and Select compute in a scratch
// register when the result shares the operand they read last; a variable shift moves its count
// to rcx first; the divisions end with a move out of rax or rdx.
TG_INTERNAL bool x64_target_reads_first(void *ctx, tgInstr const *in) {
	(void)ctx;
	switch (in->op) {
	case tgOp_Lea:
	case tgOp_Load:
	case tgOp_Copy:
	case tgOp_Trunc:
	case tgOp_Bitcast:
	case tgOp_Zext:
	case tgOp_Sext:
	case tgOp_Add:
	case tgOp_Sub:
	case tgOp_Mul:
	case tgOp_SDiv:
	case tgOp_UDiv:
	case tgOp_SRem:
	case tgOp_URem:
	case tgOp_And:
	case tgOp_Or:
	case tgOp_Xor:
	case tgOp_Shl:
	case tgOp_LShr:
	case tgOp_AShr:
	case tgOp_Neg:
	case tgOp_Not:
	case tgOp_Select:
	case tgOp_FAdd:
	case tgOp_FSub:
	case tgOp_FMul:
	case tgOp_FDiv:
	case tgOp_FNeg:
	case tgOp_Sqrt:
		return true;
	}
	return false;
}

TG_INTERNAL void x64_target_wants(void *ctx, tgProc *p, tgInstr const *in, tgNoteWantProc note, void *note_ctx) {
	x64RegTarget const *t = (x64RegTarget const *)ctx;
	if (in->op != tgOp_Call && in->op != tgOp_Syscall) return;
	tgCall const *c = &p->calls.data[(isize)in->imm];
	for (isize i = 0; i < c->args.count; i++) {
		tgCallArg const *arg = &c->args.data[i];
		if (arg->kind == tgCallArg_Gpr && (t->caller_x & (1u << arg->reg))) note(note_ctx, arg->vreg, arg->reg);
		if (arg->kind == tgCallArg_Xmm && (t->caller_v & (1u << arg->reg)) && tg_type_is_float(arg->type)) note(note_ctx, arg->vreg, TG_FREG + arg->reg);
	}
}

// Defined below, with the passes over the whole procedure.
TG_INTERNAL bool x64_can_skip_frame(x64Lower *L, bool sp_moves);
TG_INTERNAL void x64_fold_proc(x64Lower *L);
TG_INTERNAL void x64_written_regs(x64Lower *L, u32 *gprs, u32 *floats);

TG_INTERNAL void x64_lower_layout(x64Lower *L) {
	tgProc *p = L->p;
	bool win = tg_is_win64(L->p->m);
	u32 const rbx_r12_r15 = (1u << RBX) | (1u << R12) | (1u << R13) | (1u << R14) | (1u << R15);
	u32 const si_di = (1u << RSI) | (1u << RDI);
	u32 const r8_r9 = (1u << R8) | (1u << R9);
	tgRegPools pools;
	memset(&pools, 0, sizeof(pools));
	if (win) {
		pools.caller_x = r8_r9;
		pools.callee_x = rbx_r12_r15 | si_di;
		pools.caller_v = 0x0030;
		pools.callee_v = 0xffc0;
		pools.callee_weight = 3;
	} else {
		pools.caller_x = r8_r9 | si_di;
		pools.callee_x = rbx_r12_r15;
		pools.caller_v = 0xfff0;
		pools.callee_v = 0;
		pools.callee_weight = 3;
	}
	if (p->naked) memset(&pools, 0, sizeof(pools));
	tgRegAlloc R;
	memset(&R, 0, sizeof(R));
	x64RegTarget xt;
	xt.caller_x = pools.caller_x;
	xt.caller_v = pools.caller_v;
	xt.o2 = L->o2;
	tgRegTarget target;
	target.ctx = &xt;
	target.clobbers = x64_target_clobbers;
	target.wants = x64_target_wants;
	target.reads_first = L->o2 ? x64_target_reads_first : NULL;
	TG_STAGE(L->p->m, "tinygen: regalloc");
	tg_alloc_regs(p, &R, pools, &target);
	TG_STAGE_END(L->p->m);
	L->uses      = R.uses;
	L->reg       = R.reg;
	L->is_const  = R.is_const;
	L->cval      = R.cval;
	L->in_block  = R.in_block;
	L->local_reg = R.local_reg;
	L->remat     = R.remat;
	L->rmem      = R.rmem;
	L->used_x    = R.used_x;
	L->max_call_stack = R.max_call_stack;
	if (L->o2) {
		// the registers and slots of the folded instructions are not written: fewer saves. The
		// slots move below the saves at the end.
		i32 slots = 0;
		tg_alloc_slots(p, &R, &slots);
		L->slot = R.slot;
		x64_fold_proc(L);
		u32 gprs = 0, floats = 0;
		x64_written_regs(L, &gprs, &floats);
		R.used_x &= gprs;
		R.used_v &= floats;
		L->used_x = R.used_x;
	}
	tg_array_free(&R.clean);
	tg_array_free(&R.via);

	// A narrow load fills its register zero extended, and a zext leaves it zero above the source.
	tg_array_make(tg_proc_arena(L->p), &L->zx, p->vregs.count);
	for (isize bi = 0; bi < p->order.count; bi++) {
		tgBlock *b = p->order.data[bi];
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr const *in = &b->instrs.data[ii];
			if (in->dst == 0 || R.facts.data[in->dst].defs != 1) continue;
			if (in->op == tgOp_Load && tg_type_is_int(in->type) && tg_type_size(in->type) < 8) {
				L->zx.data[in->dst] = (u8)tg_type_size(in->type);
			} else if (in->op == tgOp_Zext && tg_type_size((tgType)in->aux) < 8) {
				L->zx.data[in->dst] = (u8)tg_type_size((tgType)in->aux);
			}
		}
	}

	// the callee saved registers in use, saved in this order
	L->saved_count = 0;
	u8 const order[5] = {RBX, R12, R13, R14, R15};
	for (i32 i = 0; i < 5; i++) {
		u8 r = order[i];
		if (R.used_x & (1u << r)) L->saved[L->saved_count++] = r;
	}
	L->saved_v_count = 0;
	if (win) {
		for (u8 r = 6; r < 16; r++) {
			if (R.used_v & (1u << r)) L->saved_v[L->saved_v_count++] = r;
		}
	}
	i32 cur = 0;
	if (!win) {
		for (i32 i = 0; i < L->saved_count; i++) {
			cur += 8;
			L->save_offset[i] = -cur;
		}
	}

	// vreg slots nearest rbp, where one byte offsets reach them
	if (L->o2) {
		i32 low = cur;
		for (isize v = 0; v < L->slot.count; v++) {
			if (L->slot.data[v] == 0) continue;
			L->slot.data[v] -= cur;
			low = tg_max(low, -L->slot.data[v]);
		}
		cur = low;
	} else {
		tg_alloc_slots(p, &R, &cur);
		L->slot = R.slot;
	}

	// the locals add up in 64 bits, so that a frame past TG_MAX_FRAME fails and does not wrap
	i64 low = cur;
	for (isize i = 0; i < p->locals.count; i++) {
		tgLocal *l = &p->locals.data[i];
		if (L->local_reg.data[i] >= 0) {
			l->frame_offset = 0; // it lives in its register
			continue;
		}
		if (l->size > TG_MAX_FRAME || l->over_align > TG_MAX_FRAME || low > TG_MAX_FRAME) {
			low = TG_MAX_FRAME + 1; // too large, the check below fails it
			break;
		}
		if (l->over_align > 16) {
			// the frame is only 16 byte aligned, the prologue picks an aligned spot in the raw area
			low = tg_round_up(low + l->size + l->over_align - 16, 16);
			l->raw_offset = (i32)-low;
			low = tg_round_up(low + 8, 8);
			l->frame_offset = (i32)-low;
			continue;
		}
		low = tg_round_up(low + l->size, l->align);
		l->frame_offset = (i32)-low;
	}

	// the outgoing argument area: with over-aligned stack arguments, its alignment, so the
	// allocas above it, see tgOp_Alloca, stay clear of the frame
	i64 args = tg_round_up(L->max_call_stack, tg_max(16, p->call_align));
	i64 frame = tg_round_up(low, 16) + args;
	if (frame > TG_MAX_FRAME) {
		tg_fail(p, "stack frame too large");
		frame = 0;
	}
	L->frame_size = (i32)frame;
	if (L->o2) L->no_frame = x64_can_skip_frame(L, R.sp_moves);
}

////////////////////////////////////////////////////////////////
// Operands
////////////////////////////////////////////////////////////////

// v's value of `size` bytes extended as `ext` asks
TG_INTERNAL i64 x64_ext_value(i64 v, i32 size, tgExtKind ext) {
	if (size >= 8 || ext == tgExt_None) return v;
	u64 mask = (1ull << (8*size)) - 1;
	u64 u = (u64)v & mask;
	if (ext == tgExt_Sign && (u >> (8*size - 1))) u |= ~mask;
	return (i64)u;
}

TG_INTERNAL bool x64_is_const(x64Lower *L, u32 v, i64 *value) {
	if (v == 0 || !L->is_const.data[v]) return false;
	*value = L->cval.data[v];
	return true;
}

// v as the sign extended imm32 of a `size` byte operation
TG_INTERNAL bool x64_imm(x64Lower *L, u32 v, i32 size, i32 *imm) {
	i64 k = 0;
	if (!x64_is_const(L, v, &k)) return false;
	if (size >= 8 && (k < -0x80000000ll || k > 0x7fffffffll)) return false;
	*imm = (i32)k;
	return true;
}

// Whether v's instruction is left to the one reading v, see x64_fold_proc.
TG_INTERNAL bool x64_folded(x64Lower *L, u32 v) { return L->o2 && v != 0 && L->fold.data[v] != 0; }

// Whether v lives in a general register, and reading it is reading that.
TG_INTERNAL bool x64_in_gpr(x64Lower *L, u32 v) {
	return v != 0 && !L->is_const.data[v] && !L->remat.data[v] && !x64_folded(L, v) &&
	       L->reg.data[v] != TG_NOREG && L->reg.data[v] < TG_FREG;
}

// Whether computing the operand v reads the register r (a float one is TG_FREG + n).
TG_INTERNAL bool x64_reads(x64Lower *L, u32 v, i8 r) {
	if (v == 0 || L->is_const.data[v] || L->remat.data[v]) return false;
	if (!x64_folded(L, v)) return L->reg.data[v] == r;
	tgInstr const *def = L->def.data[v];
	if (def->op == tgOp_Load) return def->mem.kind == tgMem_Reg && x64_reads(L, def->mem.base, r);
	x64Amode const *am = &L->am.data[v];
	return x64_reads(L, am->b, r) || x64_reads(L, am->x, r);
}

// mov reg, imm; O2 zeroes with xor where the flags are free.
TG_INTERNAL void x64_set_imm(x64Lower *L, u8 reg, u64 imm) {
	if (L->o2 && imm == 0 && !L->keep_flags && L->flags_vreg == 0) x64_alu_r_rm(&L->a, ALU_XOR, 4, reg, x64_r(reg));
	else x64_mov_r_imm(&L->a, reg, imm);
}

TG_INTERNAL x64Opnd x64_slot(x64Lower *L, u32 v) {
	TG_ASSERT(v != 0 && L->reg.data[v] == TG_NOREG && !L->is_const.data[v] && !L->remat.data[v]);
	return x64_m(RBP, L->slot.data[v]);
}

// mov dst, src extended from `size` bytes as `ext` asks; tgExt_None leaves the high bytes as they come
TG_INTERNAL void x64_extend(tgAsm *a, tgExtKind ext, i32 size, u8 dst, u8 src) {
	if (size >= 8 || ext == tgExt_None) {
		if (dst != src) x64_mov_r_rm(a, 8, dst, x64_r(src));
		return;
	}
	x64_load_ext(a, size, ext == tgExt_Sign, dst, x64_r(src));
}

TG_INTERNAL void x64_movaps(tgAsm *a, u8 x, u8 y) {
	if (x != y) x64_enc(a, X64_0F, 0x28, x, x64_r(y), 0);
}

// Defined below; x64_src and it call each other.
TG_INTERNAL x64Opnd x64_mem_opnd(x64Lower *L, tgMem m, u8 scratch);
TG_INTERNAL x64Opnd x64_amode_opnd(x64Lower *L, x64Amode const *am, i32 offset, u8 scratch);

// A gpr holding v: its own, or `scratch` loaded with it. Narrow values come extended as `ext`
// asks; with tgExt_None only the low `size` bytes mean anything.
TG_INTERNAL u8 x64_src(x64Lower *L, u32 v, u8 scratch, i32 size, tgExtKind ext) {
	TG_ASSERT(v != 0);
	tgAsm *a = &L->a;
	bool extend = size < 8 && ext != tgExt_None;
	i64 k = 0;
	if (x64_is_const(L, v, &k)) {
		u64 u = (u64)x64_ext_value(k, size, ext);
		if (!extend && size <= 4) u = (u32)u; // the short form
		x64_set_imm(L, scratch, u);
		return scratch;
	}
	if (x64_folded(L, v)) {
		tgInstr const *def = L->def.data[v];
		TG_ASSERT(def->op == tgOp_Load); // only memory operands and leas read a folded address
		TG_ASSERT(tg_type_is_int(def->type) && (ext != tgExt_Sign || tg_type_size(def->type) == size));
		x64_load_ext(a, tg_type_size(def->type), ext == tgExt_Sign, scratch, x64_mem_opnd(L, def->mem, R11));
		return scratch;
	}
	if (L->remat.data[v]) {
		x64_lea(a, scratch, x64_mem_opnd(L, L->rmem.data[v], scratch));
		return scratch;
	}
	i8 r = L->reg.data[v];
	if (r >= TG_FREG) {
		x64_movd_rm_x(a, 8, x64_r(scratch), (u8)(r - TG_FREG));
		return scratch;
	}
	if (r != TG_NOREG) {
		// zero above fewer bytes than `size`, it reads the same sign extended
		u8 zx = L->zx.data[v];
		if (!extend || (zx != 0 && (ext == tgExt_Zero ? zx <= size : zx < size))) return (u8)r;
		x64_extend(a, ext, size, scratch, (u8)r);
		return scratch;
	}
	x64_load_ext(a, tg_min(size, 8), ext == tgExt_Sign, scratch, x64_slot(L, v));
	return scratch;
}

// Like x64_src, into exactly `reg`.
TG_INTERNAL void x64_get(x64Lower *L, u8 reg, u32 v, i32 size, tgExtKind ext) {
	u8 r = x64_src(L, v, reg, size, ext);
	if (r != reg) x64_mov_r_rm(&L->a, 8, reg, x64_r(r));
}

// v as an operand of a `size` byte instruction: its register or slot, or `scratch` loaded with it.
TG_INTERNAL x64Opnd x64_opnd(x64Lower *L, u32 v, u8 scratch, i32 size) {
	if (x64_folded(L, v) && L->def.data[v]->op == tgOp_Load) return x64_mem_opnd(L, L->def.data[v]->mem, R11);
	bool computed = v == 0 || L->is_const.data[v] || L->remat.data[v];
	i8 r = !computed ? L->reg.data[v] : TG_NOREG;
	if (!computed && r == TG_NOREG) return x64_slot(L, v);
	if (r != TG_NOREG && r < TG_FREG) return x64_r((u8)r);
	return x64_r(x64_src(L, v, scratch, size, tgExt_None));
}

// An xmm register holding v's `size` byte float: its own, or `scratch` loaded with it.
TG_INTERNAL u8 x64_srcf(x64Lower *L, u32 v, u8 scratch, i32 size) {
	TG_ASSERT(v != 0);
	tgAsm *a = &L->a;
	i64 k = 0;
	if (x64_is_const(L, v, &k)) {
		x64_mov_r_imm(a, R10, (u64)k);
		x64_movd_x_rm(a, 8, scratch, x64_r(R10));
		return scratch;
	}
	if (x64_folded(L, v)) {
		x64_movs_x_rm(a, tg_type_size(L->def.data[v]->type), scratch, x64_mem_opnd(L, L->def.data[v]->mem, R11));
		return scratch;
	}
	i8 r = L->reg.data[v];
	if (r >= TG_FREG) return (u8)(r - TG_FREG);
	if (r != TG_NOREG) {
		x64_movd_x_rm(a, 8, scratch, x64_r((u8)r));
		return scratch;
	}
	x64_movs_x_rm(a, size == 4 ? 4 : 8, scratch, x64_slot(L, v));
	return scratch;
}

TG_INTERNAL void x64_getf(x64Lower *L, u8 x, u32 v, i32 size) {
	x64_movaps(&L->a, x, x64_srcf(L, v, x, size));
}

// v as the float operand of an sse instruction: its register or slot, or `scratch` loaded with it.
TG_INTERNAL x64Opnd x64_opndf(x64Lower *L, u32 v, u8 scratch, i32 size) {
	if (x64_folded(L, v)) return x64_mem_opnd(L, L->def.data[v]->mem, R11);
	if (v != 0 && !L->is_const.data[v] && L->reg.data[v] == TG_NOREG) return x64_slot(L, v);
	return x64_r(x64_srcf(L, v, scratch, size));
}

// The gpr to compute v into: its own, or `scratch`. x64_put finishes the definition.
TG_INTERNAL u8 x64_dst(x64Lower *L, u32 v, u8 scratch) {
	i8 r = L->reg.data[v];
	return r != TG_NOREG && r < TG_FREG ? (u8)r : scratch;
}

TG_INTERNAL u8 x64_dstf(x64Lower *L, u32 v, u8 scratch) {
	i8 r = L->reg.data[v];
	return r >= TG_FREG ? (u8)(r - TG_FREG) : scratch;
}

// Defines v from the gpr `reg`.
TG_INTERNAL void x64_put(x64Lower *L, u32 v, u8 reg) {
	TG_ASSERT(v != 0 && !L->is_const.data[v]);
	tgAsm *a = &L->a;
	i8 r = L->reg.data[v];
	if (r >= TG_FREG) {
		x64_movd_x_rm(a, 8, (u8)(r - TG_FREG), x64_r(reg));
	} else if (r != TG_NOREG) {
		if (r != reg) x64_mov_r_rm(a, 8, (u8)r, x64_r(reg));
	} else {
		x64_mov_rm_r(a, 8, x64_slot(L, v), reg);
	}
}

// Defines v from the `size` byte float in the xmm register `x`.
TG_INTERNAL void x64_putf(x64Lower *L, u32 v, u8 x, i32 size) {
	TG_ASSERT(v != 0 && !L->is_const.data[v]);
	tgAsm *a = &L->a;
	i8 r = L->reg.data[v];
	if (r >= TG_FREG) {
		x64_movaps(a, (u8)(r - TG_FREG), x);
	} else if (r != TG_NOREG) {
		x64_movd_rm_x(a, 8, x64_r((u8)r), x);
	} else {
		x64_movs_rm_x(a, size == 4 ? 4 : 8, x64_slot(L, v), x);
	}
}

// A machine memory operand for an IR memory reference. May clobber `scratch`.
TG_INTERNAL x64Opnd x64_mem_opnd(x64Lower *L, tgMem m, u8 scratch) {
	tgAsm *a = &L->a;
	switch (m.kind) {
	case tgMem_Local: {
		TG_ASSERT(L->local_reg.data[m.base] < 0);
		tgLocal const *l = &L->p->locals.data[m.base];
		if (l->over_align > 16) {
			x64_mov_r_rm(a, 8, scratch, x64_m(RBP, l->frame_offset));
			return x64_m(scratch, (i32)m.offset);
		}
		return x64_m(RBP, l->frame_offset + (i32)m.offset);
	}
	case tgMem_Incoming:
		return x64_m(RBP, L->incoming_base + (i32)m.offset);
	case tgMem_Reg:
		if (x64_folded(L, m.base)) return x64_amode_opnd(L, &L->am.data[m.base], m.offset, scratch);
		if (L->remat.data[m.base]) {
			// the frame address folds into the access
			tgMem f = L->rmem.data[m.base];
			f.offset += m.offset;
			return x64_mem_opnd(L, f, scratch);
		}
		return x64_m(x64_src(L, m.base, scratch, 8, tgExt_None), (i32)m.offset);
	case tgMem_Sym: {
		u16 flags = tg_lower_sym_flags(L->p->m, m.base);
		if ((flags & tgSymbolFlag_TLS) && tg_is_win64(L->p->m)) {
			return x64_win64_tls_opnd(L, m, scratch);
		}
		if ((flags & tgSymbolFlag_Undef) && tg_is_win64(L->p->m)) {
			// Windows has no GOT: only a DLL's data goes through the import table, the rest is direct
			if ((flags & tgSymbolFlag_DllImport) && !(flags & tgSymbolFlag_Func)) return x64_win64_import_opnd(L, m, scratch);
			return x64_m_sym((i32)m.base, (i32)m.offset, tgReloc_PC32);
		}
		if (flags & tgSymbolFlag_TLS) {
			TG_ASSERT_MSG(!tg_is_darwin(L->p->m), "a thread local symbol is reached through tgOp_TlsAddr");
			// initial exec: the thread pointer plus the variable's offset from the GOT
			// mov scratch, fs:[0]
			tg_b(a, 0x64);
			tg_b(a, (u8)(0x48 | ((scratch & 8) ? 4 : 0)));
			tg_b(a, 0x8B);
			tg_b(a, (u8)(0x04 | ((scratch & 7) << 3)));
			tg_b(a, 0x25);
			tg_u32(a, 0);
			// add scratch, [rip + sym@GOTTPOFF]
			x64_enc(a, X64_W, 0x03, scratch, x64_m_sym((i32)m.base, 0, tgReloc_GOTTPOFF), 0);
			return x64_m(scratch, (i32)m.offset);
		}
		// Windows has no GOT: dllexport does not make a symbol preemptible
		bool preemptible = (flags & tgSymbolFlag_Export) && tg_is_pic(L->p->m) && !tg_is_win64(L->p->m);
		if (((flags & tgSymbolFlag_Foreign) && (flags & tgSymbolFlag_Undef)) || preemptible) {
			// mov scratch, [rip + sym@GOTPCREL]
			x64_enc(a, X64_W, 0x8B, scratch, x64_m_sym((i32)m.base, 0, tgReloc_REX_GOTPCRELX), 0);
			return x64_m(scratch, (i32)m.offset);
		}
		return x64_m_sym((i32)m.base, (i32)m.offset, tgReloc_PC32);
	}
	}
	TG_PANIC("bad mem");
	return x64_r(0);
}

// The operand [am + offset]. May clobber `scratch` and, for an index without a register, r10
// (r11 when `scratch` is r10).
TG_INTERNAL x64Opnd x64_amode_opnd(x64Lower *L, x64Amode const *am, i32 offset, u8 scratch) {
	u32 b = am->b, x = am->x;
	// a frame address folds as the base
	if (am->s == 1 && L->remat.data[x] && !L->remat.data[b]) tg_swap(u32, b, x);
	u8 rx = am->s != 0 ? x64_src(L, x, scratch == R10 ? R11 : R10, 8, tgExt_None) : 0;
	x64Opnd o = x64_mem_opnd(L, tg_mem(tgMem_Reg, b, am->d + offset), scratch);
	return am->s != 0 ? x64_m_sib(o.reg, rx, am->s, o.disp) : o;
}

// A memory operand that takes no rip relative form: a symbol's address goes in `scratch` first.
TG_INTERNAL x64Opnd x64_mem_base(x64Lower *L, tgMem m, u8 scratch) {
	x64Opnd o = x64_mem_opnd(L, m, scratch);
	TG_ASSERT(o.scale == 0);
	if (o.reg == X64_RIP) {
		x64_lea(&L->a, scratch, o);
		o = x64_m(scratch, 0);
	}
	return o;
}

TG_INTERNAL void x64_load_xmm(x64Lower *L, u8 x, x64Opnd m, i32 size) {
	tgAsm *a = &L->a;
	switch (size) {
	case 2:
		x64_load_ext(a, 2, false, R10, m);
		x64_movd_x_rm(a, 4, x, x64_r(R10));
		break;
	case 4: x64_movs_x_rm(a, 4, x, m); break;
	case 6: {
		// three f16s: movss the low four bytes, then pinsrw x, [m+4], 2
		x64_movs_x_rm(a, 4, x, m);
		x64Opnd m2 = m;
		m2.disp += 4;
		x64_enc(a, X64_P66|X64_0F, 0xC4, x, m2, 1);
		tg_b(a, 2);
		break;
	}
	case 8: x64_movs_x_rm(a, 8, x, m); break;
	case 16: x64_movups_x_m(a, x, m); break;
	case 32: case 64: x64_vmovups_wide(a, size, true, x, m); break;
	default:
		TG_PANIC("bad xmm load size");
	}
}

TG_INTERNAL void x64_store_xmm(x64Lower *L, x64Opnd m, u8 x, i32 size) {
	tgAsm *a = &L->a;
	switch (size) {
	case 2:
		x64_movd_rm_x(a, 4, x64_r(R10), x);
		x64_mov_rm_r(a, 2, m, R10);
		break;
	case 4: x64_movs_rm_x(a, 4, m, x); break;
	case 6: {
		x64_movs_rm_x(a, 4, m, x);
		// pextrw r10d, x, 2
		x64_enc(a, X64_P66|X64_0F, 0xC5, R10, x64_r(x), 0);
		tg_b(a, 2);
		x64Opnd m2 = m;
		m2.disp += 4;
		x64_mov_rm_r(a, 2, m2, R10);
		break;
	}
	case 8: x64_movs_rm_x(a, 8, m, x); break;
	case 16: x64_movups_m_x(a, m, x); break;
	case 32: case 64: x64_vmovups_wide(a, size, false, x, m); break;
	default:
		TG_PANIC("bad xmm store size");
	}
}

// Loads `size` (1..8) bytes from memory into a gpr, zero extended.
TG_INTERNAL void x64_load_bytes_gpr(x64Lower *L, u8 reg, x64Opnd m, i32 size, tgExtKind ext) {
	tgAsm *a = &L->a;
	switch (size) {
	case 1: case 2: case 4: case 8:
		x64_load_ext(a, size, ext == tgExt_Sign, reg, m);
		return;
	}
	// odd sizes: assemble from pieces, high part first
	TG_ASSERT(m.is_mem && m.reg != X64_RIP);
	TG_ASSERT(reg != R10 && m.reg != R10);
	i32 lo = size > 4 ? 4 : 2;
	x64_load_ext(a, lo, false, reg, m);
	i32 rest = size - lo;
	x64Opnd m2 = m;
	m2.disp += lo;
	if (rest == 1 || rest == 2 || rest == 4) {
		x64_load_ext(a, rest, false, R10, m2);
	} else {
		// rest == 3: two bytes then one
		x64_load_ext(a, 2, false, R10, m2);
		x64Opnd m3 = m;
		m3.disp += lo + 2;
		x64_push(a, reg);
		x64_load_ext(a, 1, false, reg, m3);
		x64_shift_imm(a, 4, 8, x64_r(reg), 16);
		x64_alu_r_rm(a, ALU_OR, 8, R10, x64_r(reg));
		x64_pop(a, reg);
	}
	x64_shift_imm(a, 4, 8, x64_r(R10), (u8)(8*lo));
	x64_alu_r_rm(a, ALU_OR, 8, reg, x64_r(R10));
}

// Stores the low `size` (1..8) bytes of a gpr. Clobbers the register for odd sizes.
TG_INTERNAL void x64_store_bytes_gpr(x64Lower *L, x64Opnd m, u8 reg, i32 size) {
	tgAsm *a = &L->a;
	switch (size) {
	case 1: case 2: case 4: case 8:
		x64_mov_rm_r(a, size, m, reg);
		return;
	}
	i32 off = 0;
	while (size > 0) {
		i32 chunk = size >= 4 ? 4 : (size >= 2 ? 2 : 1);
		x64Opnd mm = m;
		mm.disp += off;
		x64_mov_rm_r(a, chunk, mm, reg);
		x64_shift_imm(a, 5, 8, x64_r(reg), (u8)(8*chunk));
		off += chunk;
		size -= chunk;
	}
}

TG_INTERNAL x64CC x64_cc_for(tgCond c) {
	switch (c) {
	case tgCond_EQ:  return CC_E;
	case tgCond_NE:  return CC_NE;
	case tgCond_SLT: return CC_L;
	case tgCond_SLE: return CC_LE;
	case tgCond_SGT: return CC_G;
	case tgCond_SGE: return CC_GE;
	case tgCond_ULT: return CC_B;
	case tgCond_ULE: return CC_BE;
	case tgCond_UGT: return CC_A;
	case tgCond_UGE: return CC_AE;
	}
	TG_PANIC("bad cond");
	return CC_E;
}

typedef struct x64CopyChunk { i32 off; i32 size; } x64CopyChunk;

TG_INTERNAL void x64_copy_add(x64CopyChunk *chunks, i32 *count, i64 off, i32 size) {
	x64CopyChunk c;
	c.off = (i32)off;
	c.size = size;
	chunks[(*count)++] = c;
}

// Copies n bytes from [src] to [dst] with xmm0-xmm3 and rax, rcx, loading everything before
// storing anything, so the ranges may overlap. n <= X64_INLINE_COPY.
TG_INTERNAL void x64_copy_small(x64Lower *L, x64Opnd dst, x64Opnd src, i64 n) {
	tgAsm *a = &L->a;
	TG_ASSERT(n <= X64_INLINE_COPY && dst.reg != X64_RIP && src.reg != X64_RIP);
	x64CopyChunk chunks[4];
	memset(chunks, 0, sizeof(chunks));
	i32 count = 0;
	if (n >= 16) {
		// whole xmm chunks, the last one overlapping the one before
		for (i64 off = 0; off + 16 <= n; off += 16) x64_copy_add(chunks, &count, off, 16);
		if (n % 16) x64_copy_add(chunks, &count, n - 16, 16);
	} else if (n >= 8) {
		x64_copy_add(chunks, &count, 0, 8);
		if (n > 8) x64_copy_add(chunks, &count, n - 8, 8);
	} else if (n >= 4) {
		x64_copy_add(chunks, &count, 0, 4);
		if (n > 4) x64_copy_add(chunks, &count, n - 4, 4);
	} else if (n >= 2) {
		x64_copy_add(chunks, &count, 0, 2);
		if (n > 2) x64_copy_add(chunks, &count, n - 2, 2);
	} else if (n == 1) {
		x64_copy_add(chunks, &count, 0, 1);
	}
	u8 const gprs[2] = {RAX, RCX};
	for (i32 i = 0; i < count; i++) {
		x64Opnd s = src;
		s.disp += chunks[i].off;
		if (chunks[i].size == 16) x64_movups_x_m(a, (u8)(X64_F0 + i), s);
		else                      x64_load_ext(a, chunks[i].size, false, gprs[i], s);
	}
	for (i32 i = 0; i < count; i++) {
		x64Opnd d = dst;
		d.disp += chunks[i].off;
		if (chunks[i].size == 16) x64_movups_m_x(a, d, (u8)(X64_F0 + i));
		else                      x64_mov_rm_r(a, chunks[i].size, d, gprs[i]);
	}
}

// Copies n bytes from [r11] to [r10], ranges apart. Moves both pointers and clobbers rcx, xmm0.
TG_INTERNAL void x64_copy_fwd(x64Lower *L, i64 n) {
	tgAsm *a = &L->a;
	if (n <= X64_INLINE_COPY) {
		x64_copy_small(L, x64_m(R10, 0), x64_m(R11, 0), n);
		return;
	}
	// 16 bytes a round, then the last 16 bytes, overlapping
	x64_mov_r_imm(a, RCX, (u64)(n / 16));
	i64 loop = tg_pos(a);
	x64_movups_x_m(a, X64_F0, x64_m(R11, 0));
	x64_movups_m_x(a, x64_m(R10, 0), X64_F0);
	x64_alu_rm_imm(a, ALU_ADD, 8, x64_r(R11), 16);
	x64_alu_rm_imm(a, ALU_ADD, 8, x64_r(R10), 16);
	x64_alu_rm_imm(a, ALU_SUB, 4, x64_r(RCX), 1);
	i64 j = x64_jcc32(a, CC_NE);
	x64_patch_rel32(a, j, loop);
	if (n % 16) {
		i32 back = (i32)(n % 16) - 16;
		x64_movups_x_m(a, X64_F0, x64_m(R11, back));
		x64_movups_m_x(a, x64_m(R10, back), X64_F0);
	}
}

// The helpers of x64_helper.
TG_INTERNAL void x64_helper_here(tgAsm *a, i64 j) { x64_patch_rel32(a, j, tg_pos(a)); }
TG_INTERNAL void x64_helper_cmp_n(tgAsm *a, i32 k) { x64_alu_rm_imm(a, ALU_CMP, 8, x64_r(RCX), k); }
// r = base + n, the end of a range
TG_INTERNAL void x64_helper_end_of(tgAsm *a, u8 r, u8 base) {
	x64_mov_r_rm(a, 8, r, x64_r(base));
	x64_alu_r_rm(a, ALU_ADD, 8, r, x64_r(RCX));
}
// memmove: the first and the last `c` bytes, overlapping in the middle, for n in [c, 2c]
TG_INTERNAL void x64_helper_move_pair(tgAsm *a, i32 c, i64 *skip) {
	*skip = x64_jcc32(a, CC_B);
	x64_load_ext(a, c, false, R10, x64_m(RDX, 0));
	x64_helper_end_of(a, R11, RDX);
	x64_load_ext(a, c, false, R11, x64_m(R11, -c));
	x64_helper_end_of(a, RDX, RAX);
	x64_mov_rm_r(a, c, x64_m(RAX, 0), R10);
	x64_mov_rm_r(a, c, x64_m(RDX, -c), R11);
	x64_ret(a);
}
// memset: the first and the last `c` bytes
TG_INTERNAL void x64_helper_set_pair(tgAsm *a, i32 c, i64 *skip) {
	*skip = x64_jcc32(a, CC_B);
	x64_mov_rm_r(a, c, x64_m(RDX, 0), RAX);
	x64_mov_rm_r(a, c, x64_m(R11, -c), RAX);
	x64_ret(a);
}

// The module's memmove(rax, rdx, rcx) and memset(rdx, al, rcx), for sizes known at run time.
// They write only the scratch registers, so the registers intervals hold live through a call.
// Sizes up to 64 take overlapping loads and stores, larger ones rep movsb or rep stosb, with
// rsi and rdi kept in r11 and r10.
TG_INTERNAL i32 x64_helper(tgModule *m, bool set) {
	i32 *at = set ? &m->x64_set_helper : &m->x64_move_helper;
	if (*at != 0) return *at - 1;
	tgAsm as;
	memset(&as, 0, sizeof(as));
	as.m = m;
	as.code = &m->sections[tgSection_Text];
	as.relocs = &m->relocs;
	tgAsm *a = &as;
	while (a->code->count % 16 != 0) tg_b(a, 0xCC);
	i64 start = tg_pos(a);
	i32 sym = tg_symbol(m, set ? tg_str_lit("__tg_memset") : tg_str_lit("__tg_memmove"));
	m->symbols.data[sym].section = tgSection_Text;
	m->symbols.data[sym].offset = start;
	// ELF names it for debuggers and profilers, weak in case two objects bring one
	m->symbols.data[sym].flags = tgSymbolFlag_Func;
	if (!tg_is_win64(m)) m->symbols.data[sym].flags |= tgSymbolFlag_Global|tgSymbolFlag_Weak|tgSymbolFlag_Hidden;
	*at = sym + 1;

	if (!set) {
		x64_helper_cmp_n(a, 16);
		i64 j_big = x64_jcc32(a, CC_A);
		i64 skip = 0;
		x64_helper_cmp_n(a, 8);  x64_helper_move_pair(a, 8, &skip); x64_helper_here(a, skip);
		x64_helper_cmp_n(a, 4);  x64_helper_move_pair(a, 4, &skip); x64_helper_here(a, skip);
		x64_helper_cmp_n(a, 2);  x64_helper_move_pair(a, 2, &skip); x64_helper_here(a, skip);
		x64_helper_cmp_n(a, 1);
		i64 j_none = x64_jcc32(a, CC_B);
		x64_load_ext(a, 1, false, R10, x64_m(RDX, 0));
		x64_mov_rm_r(a, 1, x64_m(RAX, 0), R10);
		x64_helper_here(a, j_none);
		x64_ret(a);
		x64_helper_here(a, j_big);
		x64_helper_cmp_n(a, 64);
		i64 j_rep = x64_jcc32(a, CC_A);
		// 17..64: the first and the last 16 bytes, and the 16 after and before them when n > 32
		x64_movups_x_m(a, X64_F0, x64_m(RDX, 0));
		x64_helper_end_of(a, R11, RDX);
		x64_movups_x_m(a, X64_F3, x64_m(R11, -16));
		x64_helper_cmp_n(a, 32);
		i64 j_wide = x64_jcc32(a, CC_A);
		x64_helper_end_of(a, R11, RAX);
		x64_movups_m_x(a, x64_m(RAX, 0), X64_F0);
		x64_movups_m_x(a, x64_m(R11, -16), X64_F3);
		x64_ret(a);
		x64_helper_here(a, j_wide);
		x64_movups_x_m(a, X64_F1, x64_m(RDX, 16));
		x64_movups_x_m(a, X64_F2, x64_m(R11, -32));
		x64_helper_end_of(a, R11, RAX);
		x64_movups_m_x(a, x64_m(RAX, 0), X64_F0);
		x64_movups_m_x(a, x64_m(RAX, 16), X64_F1);
		x64_movups_m_x(a, x64_m(R11, -32), X64_F2);
		x64_movups_m_x(a, x64_m(R11, -16), X64_F3);
		x64_ret(a);
		x64_helper_here(a, j_rep);
		x64_mov_r_rm(a, 8, R10, x64_r(RDI));
		x64_mov_r_rm(a, 8, R11, x64_r(RSI));
		x64_mov_r_rm(a, 8, RDI, x64_r(RAX));
		x64_mov_r_rm(a, 8, RSI, x64_r(RDX));
		// backwards when the destination is inside the source range
		x64_alu_r_rm(a, ALU_CMP, 8, RDI, x64_r(RSI));
		i64 j_fwd = x64_jcc32(a, CC_BE);
		x64_helper_end_of(a, RAX, RSI);
		x64_alu_r_rm(a, ALU_CMP, 8, RDI, x64_r(RAX));
		i64 j_fwd2 = x64_jcc32(a, CC_AE);
		x64_lea(a, RSI, x64_m(RSI, -1));
		x64_alu_r_rm(a, ALU_ADD, 8, RSI, x64_r(RCX));
		x64_lea(a, RDI, x64_m(RDI, -1));
		x64_alu_r_rm(a, ALU_ADD, 8, RDI, x64_r(RCX));
		x64_std(a);
		x64_rep_movsb(a);
		x64_cld(a);
		i64 j_done = x64_jmp32(a);
		x64_helper_here(a, j_fwd);
		x64_helper_here(a, j_fwd2);
		x64_rep_movsb(a);
		x64_helper_here(a, j_done);
		x64_mov_r_rm(a, 8, RDI, x64_r(R10));
		x64_mov_r_rm(a, 8, RSI, x64_r(R11));
		x64_ret(a);
	} else {
		// the byte in every byte of rax
		x64_load_ext(a, 1, false, RAX, x64_r(RAX));
		x64_mov_r_imm(a, R10, 0x0101010101010101ull);
		x64_imul_r_rm(a, 8, RAX, x64_r(R10));
		x64_helper_end_of(a, R11, RDX);
		x64_helper_cmp_n(a, 16);
		i64 j_big = x64_jcc32(a, CC_A);
		i64 skip = 0;
		x64_helper_cmp_n(a, 8);  x64_helper_set_pair(a, 8, &skip); x64_helper_here(a, skip);
		x64_helper_cmp_n(a, 4);  x64_helper_set_pair(a, 4, &skip); x64_helper_here(a, skip);
		x64_helper_cmp_n(a, 2);  x64_helper_set_pair(a, 2, &skip); x64_helper_here(a, skip);
		x64_helper_cmp_n(a, 1);
		i64 j_none = x64_jcc32(a, CC_B);
		x64_mov_rm_r(a, 1, x64_m(RDX, 0), RAX);
		x64_helper_here(a, j_none);
		x64_ret(a);
		x64_helper_here(a, j_big);
		x64_helper_cmp_n(a, 64);
		i64 j_rep = x64_jcc32(a, CC_A);
		x64_movd_x_rm(a, 8, X64_F0, x64_r(RAX));
		x64_enc(a, X64_P66|X64_0F, 0x6C, X64_F0, x64_r(X64_F0), 0); // punpcklqdq
		x64_movups_m_x(a, x64_m(RDX, 0), X64_F0);
		x64_movups_m_x(a, x64_m(R11, -16), X64_F0);
		x64_helper_cmp_n(a, 32);
		i64 j_done = x64_jcc32(a, CC_BE);
		x64_movups_m_x(a, x64_m(RDX, 16), X64_F0);
		x64_movups_m_x(a, x64_m(R11, -32), X64_F0);
		x64_helper_here(a, j_done);
		x64_ret(a);
		x64_helper_here(a, j_rep);
		x64_mov_r_rm(a, 8, R10, x64_r(RDI));
		x64_mov_r_rm(a, 8, RDI, x64_r(RDX));
		x64_rep_stosb(a);
		x64_mov_r_rm(a, 8, RDI, x64_r(R10));
		x64_ret(a);
	}

	// no frame, the call's cfa holds throughout; Win64 takes a function without unwind info as a leaf
	if (!tg_is_win64(m)) {
		// the arrays live as long as the module: on the heap
		tgProcDebug dbg;
		memset(&dbg, 0, sizeof(dbg));
		dbg.name = m->symbols.data[sym].name;
		dbg.link_name = dbg.name;
		dbg.sym = sym;
		dbg.section = tgSection_Text;
		dbg.start = start;
		dbg.end = tg_pos(a);
		dbg.file_id = -1;
		dbg.line_entry_start = (i32)m->lines.count;
		dbg.naked = true;
		tg_array_add(&dbg.scope_parent, -1);
		tgScopeMark mark;
		mark.code_offset = 0;
		mark.scope = 0;
		mark.cold = false;
		tg_array_add(&dbg.scope_marks, mark);
		tg_array_add(&m->proc_debug, dbg);
	}
	m->symbols.data[sym].size = tg_pos(a) - start;
	return sym;
}

// The __imp_ symbol of `sym`, pending.
TG_INTERNAL i32 x64_lower_import_symbol(tgLowerOut *out, i32 sym) {
	for (isize i = 0; i < out->pending.count; i++) {
		if (out->pending.data[i].import_of == sym + 1) return TG_PENDING_SYM + (i32)i;
	}
	tgPendingSym ps;
	memset(&ps, 0, sizeof(ps));
	ps.import_of = sym + 1;
	tg_array_add(&out->pending, ps);
	return TG_PENDING_SYM + (i32)(out->pending.count-1);
}

// The helper is emitted when the procedure's code is appended, right before it.
TG_INTERNAL i32 x64_lower_helper(x64Lower *L, bool set) {
	tgModule *m = L->p->m;
	return tg_lower_symbol(m, L->out, set ? tg_str_lit("__tg_memset") : tg_str_lit("__tg_memmove"), 0, set ? 2 : 1);
}

////////////////////////////////////////////////////////////////
// Branches and flags
////////////////////////////////////////////////////////////////

// Where a jump to `block` goes.
TG_INTERNAL i32 x64_target(x64Lower *L, i32 block) {
	return L->thread.count > 0 ? L->thread.data[block] : block;
}

// Jumps to `block`, patched once every block is placed.
TG_INTERNAL void x64_jump(x64Lower *L, i32 block) {
	x64Fixup f;
	f.at = x64_jmp32(&L->a);
	f.block = x64_target(L, block);
	tg_array_add(&L->fixups, f);
}

// Goes to `t` when `cc` holds, else to `f`.
TG_INTERNAL void x64_branch(x64Lower *L, x64CC cc, i32 t, i32 f) {
	t = x64_target(L, t);
	f = x64_target(L, f);
	// x86 condition codes come in pairs that differ in the low bit
	if (t == L->next_block) {
		tg_swap(i32, t, f);
		cc = (x64CC)(cc ^ 1);
	}
	x64Fixup f1;
	f1.at = x64_jcc32(&L->a, cc);
	f1.block = t;
	tg_array_add(&L->fixups, f1);
	if (f != L->next_block) x64_jump(L, f);
}

// Sets the flags so that CC_NE says whether the bool v is true.
TG_INTERNAL void x64_test_bool(x64Lower *L, u32 v) {
	tgAsm *a = &L->a;
	i8 r = L->reg.data[v];
	if (!L->is_const.data[v] && r == TG_NOREG) {
		x64_alu_rm_imm(a, ALU_CMP, 1, x64_slot(L, v), 0);
		return;
	}
	u8 x = x64_src(L, v, RAX, 1, tgExt_None);
	x64_test_rm_r(a, 1, x64_r(x), x);
}

// Ends a compare: the flags hold `cc`, kept for the next instruction or put in the bool v.
TG_INTERNAL void x64_flags_result(x64Lower *L, u32 v, x64CC cc) {
	if (L->fuse) {
		L->flags_vreg = v;
		L->flags_cc = cc;
		return;
	}
	u8 d = x64_dst(L, v, RAX);
	x64_setcc(&L->a, cc, d);
	x64_load_ext(&L->a, 1, false, d, x64_r(d));
	x64_put(L, v, d);
}

TG_INTERNAL void x64_compare_result(x64Lower *L, tgInstr const *in, x64CC cc) {
	x64_flags_result(L, in->dst, cc);
}

////////////////////////////////////////////////////////////////
// x87, for long double. The x87 stack is empty between instructions, as the ABI wants it at
// calls. Scratch memory is the red zone below rsp, which SysV keeps from signal handlers.
////////////////////////////////////////////////////////////////

// An x87 instruction with a memory operand: `opcode` /`ext`.
TG_INTERNAL void x64_x87_m(tgAsm *a, u8 opcode, u8 ext, x64Opnd m) {
	x64_enc(a, 0, opcode, ext, m, 0);
}

TG_INTERNAL void x64_x87_2(tgAsm *a, u8 b0, u8 b1) {
	tg_b(a, b0);
	tg_b(a, b1);
}

TG_INTERNAL void x64_fld80(tgAsm *a, x64Opnd m)  { x64_x87_m(a, 0xDB, 5, m); }
TG_INTERNAL void x64_fstp80(tgAsm *a, x64Opnd m) { x64_x87_m(a, 0xDB, 7, m); }
// fld and fstp of a float or a double
TG_INTERNAL void x64_fld_f(tgAsm *a, i32 size, x64Opnd m)  { x64_x87_m(a, size == 4 ? 0xD9 : 0xDD, 0, m); }
TG_INTERNAL void x64_fstp_f(tgAsm *a, i32 size, x64Opnd m) { x64_x87_m(a, size == 4 ? 0xD9 : 0xDD, 3, m); }
// fild and fistp of a 32 or 64-bit int
TG_INTERNAL void x64_fild(tgAsm *a, i32 size, x64Opnd m)  { x64_x87_m(a, size == 4 ? 0xDB : 0xDF, size == 4 ? 0 : 5, m); }
TG_INTERNAL void x64_fistp(tgAsm *a, i32 size, x64Opnd m) { x64_x87_m(a, size == 4 ? 0xDB : 0xDF, size == 4 ? 3 : 7, m); }

// mov dword [rsp + disp], imm
TG_INTERNAL void x64_store_imm32_rsp(tgAsm *a, i32 disp, u32 imm) {
	x64_enc(a, 0, 0xC7, 0, x64_m(RSP, disp), 4);
	tg_u32(a, imm);
}

// fistp of st(0) to [rsp-8], rounding toward zero like C: the control word is saved at
// [rsp-16] and a truncating copy loaded from [rsp-14], then the saved one comes back.
TG_INTERNAL void x64_fistp_trunc(tgAsm *a, i32 size) {
	x64_x87_m(a, 0xD9, 7, x64_m(RSP, -16)); // fnstcw
	x64_x87_m(a, 0xD9, 7, x64_m(RSP, -14));
	x64_enc(a, 0, 0x80, 1, x64_m(RSP, -13), 1); // or byte [rsp-13], 0x0C: round toward zero
	tg_b(a, 0x0C);
	x64_x87_m(a, 0xD9, 5, x64_m(RSP, -14)); // fldcw
	x64_fistp(a, size, x64_m(RSP, -8));
	x64_x87_m(a, 0xD9, 5, x64_m(RSP, -16));
}

TG_INTERNAL void x64_lower_x87(x64Lower *L, tgInstr const *in) {
	tgAsm *a = &L->a;
	i32 size = tg_type_size(in->type);
	switch ((tgX87Op)in->aux) {
	case tgX87_Add:
	case tgX87_Sub:
	case tgX87_Mul:
	case tgX87_Div: {
		static u8 const ops[4] = {0xC1, 0xE9, 0xC9, 0xF9}; // faddp, fsubp, fmulp, fdivp st(1), st(0)
		x64_fld80(a, x64_m(x64_src(L, in->b, RAX, 8, tgExt_None), 0));
		x64_fld80(a, x64_m(x64_src(L, in->c, RCX, 8, tgExt_None), 0));
		// st(1) = st(1) op st(0), popped: [b] op [c]
		x64_x87_2(a, 0xDE, ops[in->aux - tgX87_Add]);
		x64_fstp80(a, x64_m(x64_src(L, in->a, RDX, 8, tgExt_None), 0));
		break;
	}
	case tgX87_Neg:
		x64_fld80(a, x64_m(x64_src(L, in->b, RAX, 8, tgExt_None), 0));
		x64_x87_2(a, 0xD9, 0xE0); // fchs
		x64_fstp80(a, x64_m(x64_src(L, in->a, RDX, 8, tgExt_None), 0));
		break;
	case tgX87_Cmp: {
		tgCond c = (tgCond)in->imm;
		u32 x = in->b;
		u32 y = in->c;
		if (c == tgCond_FLT || c == tgCond_FLE) {
			// a < b  <=>  b > a
			x = in->c;
			y = in->b;
		}
		x64_fld80(a, x64_m(x64_src(L, y, RAX, 8, tgExt_None), 0));
		x64_fld80(a, x64_m(x64_src(L, x, RCX, 8, tgExt_None), 0));
		x64_x87_2(a, 0xDF, 0xE9); // fucomip st(0), st(1): the flags of ucomis x, y
		x64_x87_2(a, 0xDD, 0xD8); // fstp st(0)
		switch (c) {
		case tgCond_FGT:
		case tgCond_FLT:
			x64_compare_result(L, in, CC_A);
			break;
		case tgCond_FGE:
		case tgCond_FLE:
			x64_compare_result(L, in, CC_AE);
			break;
		case tgCond_FEQ:
		case tgCond_FNE: {
			bool eq = c == tgCond_FEQ;
			// unordered sets the parity flag
			x64_setcc(a, eq ? CC_E : CC_NE, RAX);
			x64_setcc(a, eq ? CC_NP : CC_P, RCX);
			x64_alu_r_rm(a, eq ? ALU_AND : ALU_OR, 1, RAX, x64_r(RCX));
			x64_load_ext(a, 1, false, RAX, x64_r(RAX));
			x64_put(L, in->dst, RAX);
			break;
		}
		default:
			TG_PANIC("bad float cond");
		}
		break;
	}
	case tgX87_FromSI:
	case tgX87_FromUI: {
		// the destination's memory holds the int for fild
		u8 d = x64_src(L, in->a, RDX, 8, tgExt_None);
		u8 r = x64_src(L, in->c, RAX, size, tgExt_None);
		x64_mov_rm_r(a, size, x64_m(d, 0), r);
		x64_fild(a, size, x64_m(d, 0));
		if (in->aux == tgX87_FromUI) {
			// read as signed, a set top bit is 2^64 too few
			x64_test_rm_r(a, 8, x64_r(r), r);
			i64 j_pos = x64_jcc32(a, CC_NS);
			x64_store_imm32_rsp(a, -4, 0x5F800000u); // 2^64 as a float
			x64_x87_m(a, 0xD8, 0, x64_m(RSP, -4));   // fadd dword
			x64_patch_rel32(a, j_pos, tg_pos(a));
		}
		x64_fstp80(a, x64_m(d, 0));
		break;
	}
	case tgX87_FromF: {
		u8 d = x64_src(L, in->a, RDX, 8, tgExt_None);
		u8 x = x64_srcf(L, in->c, X64_F0, size);
		x64_movs_rm_x(a, size, x64_m(d, 0), x);
		x64_fld_f(a, size, x64_m(d, 0));
		x64_fstp80(a, x64_m(d, 0));
		break;
	}
	case tgX87_ToSI: {
		x64_fld80(a, x64_m(x64_src(L, in->b, RAX, 8, tgExt_None), 0));
		x64_fistp_trunc(a, size);
		u8 d = x64_dst(L, in->dst, RAX);
		x64_mov_r_rm(a, size, d, x64_m(RSP, -8));
		x64_put(L, in->dst, d);
		break;
	}
	case tgX87_ToUI: {
		x64_fld80(a, x64_m(x64_src(L, in->b, RAX, 8, tgExt_None), 0));
		x64_store_imm32_rsp(a, -4, 0x5F000000u); // 2^63 as a float
		x64_x87_m(a, 0xD9, 0, x64_m(RSP, -4));   // fld dword
		x64_x87_2(a, 0xDB, 0xE9);                // fucomi st(0), st(1): 2^63 against the value
		x64_setcc(a, CC_BE, RAX);                 // 2^63 <= value: convert value - 2^63
		i64 j_small = x64_jcc32(a, CC_A);
		x64_x87_2(a, 0xDE, 0xE9);                // fsubp: value - 2^63
		i64 j_conv = x64_jmp32(a);
		x64_patch_rel32(a, j_small, tg_pos(a));
		x64_x87_2(a, 0xDD, 0xD8);                // fstp st(0): drop 2^63
		x64_patch_rel32(a, j_conv, tg_pos(a));
		x64_fistp_trunc(a, 8);
		x64_load_ext(a, 1, false, RAX, x64_r(RAX));
		x64_shift_imm(a, 4, 8, x64_r(RAX), 63);    // shl
		x64_alu_r_rm(a, ALU_XOR, 8, RAX, x64_m(RSP, -8));
		x64_put(L, in->dst, RAX);
		break;
	}
	case tgX87_ToF: {
		x64_fld80(a, x64_m(x64_src(L, in->b, RAX, 8, tgExt_None), 0));
		x64_fstp_f(a, size, x64_m(RSP, -8));
		u8 x = x64_dstf(L, in->dst, X64_F0);
		x64_movs_x_rm(a, size, x, x64_m(RSP, -8));
		x64_putf(L, in->dst, x, size);
		break;
	}
	default:
		TG_PANIC("bad x87 op");
	}
}

////////////////////////////////////////////////////////////////
// Calls
////////////////////////////////////////////////////////////////

// No vreg lives in an argument register here but the one the argument reads, so arguments
// go straight into their registers.
TG_INTERNAL void x64_lower_call(x64Lower *L, tgCall const *c, bool is_ret) {
	tgAsm *a = &L->a;
	// stack arguments first, the argument registers are free to use as scratch
	for (isize i = 0; i < c->args.count; i++) {
		tgCallArg const *arg = &c->args.data[i];
		switch (arg->kind) {
		case tgCallArg_Stack: {
			tgType t = arg->type;
			if (tg_type_is_float(t)) {
				u8 r = x64_srcf(L, arg->vreg, X64_F0, tg_type_size(t));
				x64_movs_rm_x(a, tg_type_size(t), x64_m(RSP, arg->stack_offset), r);
			} else {
				u8 r = x64_src(L, arg->vreg, RAX, tg_type_size(t), arg->ext == tgExt_Sign ? tgExt_Sign : tgExt_Zero);
				x64_mov_rm_r(a, 8, x64_m(RSP, arg->stack_offset), r);
			}
			break;
		}
		case tgCallArg_StackMem: {
			if (arg->type == tgType_None || arg->size > 8) {
				// a by-value copy
				x64Opnd src = x64_mem_opnd(L, arg->mem, R11);
				x64_lea(a, R11, src);
				x64_lea(a, R10, x64_m(RSP, arg->stack_offset));
				x64_copy_fwd(L, arg->size);
			} else if (arg->type == tgType_V128) {
				x64Opnd src = x64_mem_opnd(L, arg->mem, R11);
				x64_movups_x_m(a, X64_F0, src);
				x64_movups_m_x(a, x64_m(RSP, arg->stack_offset), X64_F0);
			} else {
				x64Opnd src = x64_mem_base(L, arg->mem, R11);
				x64_load_bytes_gpr(L, RAX, src, arg->size, arg->ext);
				x64_mov_rm_r(a, 8, x64_m(RSP, arg->stack_offset), RAX);
			}
			break;
		}
		}
	}
	for (isize i = 0; i < c->args.count; i++) {
		tgCallArg const *arg = &c->args.data[i];
		switch (arg->kind) {
		case tgCallArg_Gpr: {
			i32 size = tg_type_size(arg->type);
			tgExtKind ext = arg->ext;
			if (size < 4 && ext == tgExt_None) ext = tgExt_Zero;
			x64_get(L, arg->reg, arg->vreg, size, ext);
			break;
		}
		case tgCallArg_Xmm:
			if (tg_type_is_float(arg->type)) {
				x64_getf(L, arg->reg, arg->vreg, tg_type_size(arg->type));
			} else {
				x64_load_xmm(L, arg->reg, x64_slot(L, arg->vreg), tg_type_size(arg->type));
			}
			break;
		case tgCallArg_GprMem: {
			tgExtKind ext = arg->ext;
			if (arg->size < 4 && ext == tgExt_None) ext = tgExt_Zero;
			if (arg->mem.kind == tgMem_Local && L->local_reg.data[arg->mem.base] >= 0) {
				// the register is callee saved, the call is in its interval
				x64_extend(a, ext, arg->size, arg->reg, (u8)L->local_reg.data[arg->mem.base]);
				break;
			}
			x64Opnd src = x64_mem_opnd(L, arg->mem, R11);
			if (src.reg == X64_RIP && (arg->size != 1 && arg->size != 2 && arg->size != 4 && arg->size != 8)) {
				x64_lea(a, R11, src);
				src = x64_m(R11, 0);
			}
			x64_load_bytes_gpr(L, arg->reg, src, arg->size, ext);
			break;
		}
		case tgCallArg_XmmMem: {
			x64Opnd src = x64_mem_opnd(L, arg->mem, R11);
			x64_load_xmm(L, arg->reg, src, arg->size);
			break;
		}
		case tgCallArg_X87Mem:
			x64_fld80(a, x64_mem_opnd(L, arg->mem, R11));
			break;
		}
	}
	if (is_ret) {
		return;
	}
	if (c->sse_count >= 0) {
		x64_set_imm(L, RAX, (u64)c->sse_count);
	}
	if (c->target_sym >= 0) {
		x64_call_sym(a, c->target_sym);
	} else {
		x64_call_rm(a, x64_r(x64_src(L, c->target_vreg, R11, 8, tgExt_None)));
	}
	for (isize i = 0; i < c->rets.count; i++) {
		tgCallRet const *r = &c->rets.data[i];
		if (r->loc == tgLoc_X87) {
			x64_fstp80(a, x64_mem_opnd(L, r->dst, R11));
			continue;
		}
		if (r->dst.kind == tgMem_Local && L->local_reg.data[r->dst.base] >= 0) {
			x64_extend(a, tgExt_Zero, r->size, (u8)L->local_reg.data[r->dst.base], r->reg);
			continue;
		}
		if (r->loc == tgLoc_Gpr) {
			x64Opnd dst = x64_mem_base(L, r->dst, R11);
			x64_mov_r_rm(a, 8, R10, x64_r(r->reg));
			x64_store_bytes_gpr(L, dst, R10, r->size);
		} else {
			x64Opnd dst = x64_mem_opnd(L, r->dst, R11);
			x64_store_xmm(L, dst, r->reg, r->size);
		}
	}
	if (c->rets.count == 1 && c->rets.data[0].loc != tgLoc_X87 &&
	    !(c->rets.data[0].dst.kind == tgMem_Local && L->local_reg.data[c->rets.data[0].dst.base] >= 0)) {
		tgCallRet const *r = &c->rets.data[0];
		tgLowerStored st;
		memset(&st, 0, sizeof(st));
		st.valid = true;
		st.fp = r->loc != tgLoc_Gpr;
		st.reg = r->reg;
		st.size = r->size;
		st.mem = r->dst;
		st.fresh = true;
		L->stored = st;
	}
}

TG_INTERNAL void x64_epilogue(x64Lower *L) {
	tgAsm *a = &L->a;
	if (L->p->naked) {
		x64_ret(a);
		return;
	}
	if (tg_is_win64(L->p->m)) {
		x64_win64_epilogue(L);
		return;
	}
	if (L->no_frame) {
		x64_ret(a);
		return;
	}
	for (i32 i = 0; i < L->saved_count; i++) {
		x64_mov_r_rm(a, 8, L->saved[i], x64_m(RBP, L->save_offset[i]));
	}
	x64_leave(a);
	x64_ret(a);
}

////////////////////////////////////////////////////////////////
// Instructions
////////////////////////////////////////////////////////////////

// O2: the add, multiply or Lea `in` with what is folded into it, as one lea.
TG_INTERNAL void x64_lower_lea(x64Lower *L, tgInstr const *in) {
	u8 d = x64_dst(L, in->dst, RAX);
	x64_lea(&L->a, d, x64_amode_opnd(L, &L->am.data[in->dst], 0, R11));
	x64_put(L, in->dst, d);
}

// O2: orders the operands of d = x op y, computed as d = x; d = d op y, and returns the register
// to compute in: `d` unless y reads it, else `scratch`. A folded load goes last, as the memory operand.
TG_INTERNAL u8 x64_order_operands(x64Lower *L, bool commutes, u32 *x, u32 *y, i8 d, u8 scratch) {
	u8 own = (u8)(d >= TG_FREG ? d - TG_FREG : d);
	if (commutes && x64_folded(L, *x) && !L->is_const.data[*y]) tg_swap(u32, *x, *y);
	if (!x64_reads(L, *y, d)) return own;
	if (!x64_folded(L, *x) && x64_reads(L, *x, d)) return own; // x is there already
	if (commutes && !x64_folded(L, *y)) {
		tg_swap(u32, *x, *y);
		return own;
	}
	return scratch;
}

TG_INTERNAL void x64_lower_instr(x64Lower *L, tgInstr const *in) {
	tgAsm *a = &L->a;
	tgProc *p = L->p;
	i32 size = tg_type_size(in->type);
	i64 k = 0;
	i32 imm = 0;
	switch (in->op) {
	case tgOp_Nop:
		if (in->imm == 1) tg_b(a, 0x90);
		break;
	case tgOp_Scope:
		break;
	case tgOp_Loc: {
		tgLineEntry e;
		memset(&e, 0, sizeof(e));
		e.code_offset = (i32)(tg_pos(a) - L->proc_start);
		e.file_id = (i32)in->a;
		e.line = (i32)in->imm;
		e.column = (i32)in->b;
		tg_array_add(&L->out->lines, e);
		break;
	}
	case tgOp_IConst:
	case tgOp_FConst: {
		i8 r = L->reg.data[in->dst];
		if (r == TG_NOREG && in->imm >= -0x80000000ll && in->imm <= 0x7fffffffll) {
			// mov qword [slot], simm32
			x64_enc(a, X64_W, 0xC7, 0, x64_slot(L, in->dst), 4);
			tg_u32(a, (u32)(i32)in->imm);
			break;
		}
		if (L->o2 && in->imm == 0 && r >= TG_FREG) {
			x64_xorps(a, (u8)(r - TG_FREG), (u8)(r - TG_FREG));
			break;
		}
		u8 d = x64_dst(L, in->dst, RAX);
		x64_set_imm(L, d, (u64)in->imm);
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_Lea: {
		if (L->remat.data[in->dst]) break;
		u8 d = x64_dst(L, in->dst, RAX);
		x64Opnd m = x64_mem_opnd(L, in->mem, R11);
		if (m.is_mem && m.reg != X64_RIP && m.disp == 0 && m.scale == 0) {
			if (m.reg != d) x64_mov_r_rm(a, 8, d, x64_r(m.reg));
		} else {
			x64_lea(a, d, m);
		}
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_Load:
	case tgOp_AtomicLoad: {
		bool fp = tg_type_is_float(in->type);
		if (in->mem.kind == tgMem_Local && L->local_reg.data[in->mem.base] >= 0) {
			i8 lr = L->local_reg.data[in->mem.base];
			if (lr >= TG_FREG) x64_putf(L, in->dst, (u8)(lr - TG_FREG), size);
			else               x64_put(L, in->dst, (u8)lr);
			break;
		}
		tgLowerStored const *st = &L->stored;
		if (in->op == tgOp_Load && st->valid && st->mem.kind == in->mem.kind && st->mem.base == in->mem.base && st->mem.offset == in->mem.offset &&
		    st->size == size && st->fp == fp && !(in->flags & tgInstrFlag_Volatile)) {
			if (fp) {
				x64_putf(L, in->dst, st->reg, size);
			} else {
				u8 d = x64_dst(L, in->dst, RAX);
				x64_extend(a, tgExt_Zero, size, d, st->reg);
				x64_put(L, in->dst, d);
			}
			break;
		}
		x64Opnd m = x64_mem_opnd(L, in->mem, R11);
		if (fp) {
			u8 d = x64_dstf(L, in->dst, X64_F0);
			x64_movs_x_rm(a, size, d, m);
			x64_putf(L, in->dst, d, size);
		} else {
			u8 d = x64_dst(L, in->dst, RAX);
			x64_load_ext(a, size, false, d, m);
			x64_put(L, in->dst, d);
		}
		break;
	}
	case tgOp_Store: {
		if (in->mem.kind == tgMem_Local && L->local_reg.data[in->mem.base] >= 0) {
			i8 lr = L->local_reg.data[in->mem.base];
			// zero extended, as a load from memory would give it back
			if (lr >= TG_FREG) x64_getf(L, (u8)(lr - TG_FREG), in->a, size);
			else               x64_get(L, (u8)lr, in->a, size, tgExt_Zero);
			break;
		}
		tgLowerStored st;
		memset(&st, 0, sizeof(st));
		st.valid = true;
		st.fp = tg_type_is_float(in->type);
		st.reg = 0;
		st.size = size;
		st.mem = in->mem;
		st.fresh = true;
		if (st.fp) {
			st.reg = x64_srcf(L, in->a, X64_F0, size);
			x64Opnd m = x64_mem_opnd(L, in->mem, R11);
			x64_movs_rm_x(a, size, m, st.reg);
		} else if (x64_imm(L, in->a, size, &imm)) {
			x64Opnd m = x64_mem_opnd(L, in->mem, R11);
			// mov rm, imm, sign extended for qwords
			x64_enc(a, x64_size_flags(size), size == 1 ? 0xC6 : 0xC7, 0, m, tg_min(size, 4));
			switch (size) {
			case 1: tg_b(a, (u8)imm); break;
			case 2: tg_u16(a, (u16)imm); break;
			default: tg_u32(a, (u32)imm); break;
			}
			st.valid = false;
		} else {
			// the value first, the address may need r11
			st.reg = x64_src(L, in->a, RAX, size, tgExt_None);
			x64Opnd m = x64_mem_opnd(L, in->mem, R11);
			x64_mov_rm_r(a, size, m, st.reg);
		}
		if (!(in->flags & tgInstrFlag_Volatile) && st.valid) L->stored = st;
		break;
	}
	case tgOp_AtomicStore: {
		x64_get(L, RAX, in->a, size, tgExt_None);
		x64Opnd m = x64_mem_opnd(L, in->mem, R11);
		// xchg is a full barrier
		x64_enc(a, x64_size_flags(size), size == 1 ? 0x86 : 0x87, RAX, m, 0);
		break;
	}
	case tgOp_Copy:
	case tgOp_Trunc:
	case tgOp_Bitcast: {
		bool df = tg_type_is_float(p->vregs.data[in->dst]);
		bool sf = tg_type_is_float(p->vregs.data[in->a]);
		if (df && sf) {
			i32 fs = tg_type_size(p->vregs.data[in->dst]);
			x64_putf(L, in->dst, x64_srcf(L, in->a, x64_dstf(L, in->dst, X64_F0), fs), fs);
			break;
		}
		u8 d = x64_dst(L, in->dst, RAX);
		x64_put(L, in->dst, x64_src(L, in->a, d, 8, tgExt_None));
		break;
	}

	case tgOp_Add:
	case tgOp_Sub:
	case tgOp_And:
	case tgOp_Or:
	case tgOp_Xor: {
		x64AluOp op = ALU_ADD;
		switch (in->op) {
		case tgOp_Add: op = ALU_ADD; break;
		case tgOp_Sub: op = ALU_SUB; break;
		case tgOp_And: op = ALU_AND; break;
		case tgOp_Or:  op = ALU_OR;  break;
		case tgOp_Xor: op = ALU_XOR; break;
		}
		// narrow values compute in 32 bits, only their low bytes mean anything
		i32 s = tg_max(size, 4);
		if (L->o2 && L->am.data[in->dst].lea) {
			x64_lower_lea(L, in);
			break;
		}
		bool commutes = in->op != tgOp_Sub;
		u32 x = in->a, y = in->b;
		if (commutes && L->is_const.data[x] && !L->is_const.data[y]) tg_swap(u32, x, y);
		u8 d = x64_dst(L, in->dst, RAX);
		if (L->o2) {
			d = x64_order_operands(L, commutes, &x, &y, (i8)d, RAX);
			if (in->op == tgOp_Add && x64_in_gpr(L, x) && x64_in_gpr(L, y) && L->reg.data[x] != (i8)d) {
				x64_lea(a, d, x64_m_sib((u8)L->reg.data[x], (u8)L->reg.data[y], 1, 0));
				x64_put(L, in->dst, d);
				break;
			}
		} else if (!L->is_const.data[y] && L->reg.data[y] == (i8)d) {
			if (commutes) tg_swap(u32, x, y);
			else          d = RAX;
		}
		i8 rx = L->is_const.data[x] ? TG_NOREG : L->reg.data[x];
		if ((in->op == tgOp_Add || in->op == tgOp_Sub) && rx != TG_NOREG && rx < TG_FREG && rx != (i8)d &&
		    x64_imm(L, y, 8, &imm) && imm != INT32_MIN) {
			// a three operand add
			x64_lea(a, d, x64_m((u8)rx, in->op == tgOp_Add ? imm : -imm));
			x64_put(L, in->dst, d);
			break;
		}
		x64_get(L, d, x, s, tgExt_None);
		if (x64_imm(L, y, s, &imm)) {
			x64_alu_rm_imm(a, op, s, x64_r(d), imm);
		} else {
			x64_alu_r_rm(a, op, s, d, x64_opnd(L, y, RCX, s));
		}
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_Mul: {
		i32 s = tg_max(size, 4);
		if (L->o2 && L->am.data[in->dst].lea) {
			x64_lower_lea(L, in);
			break;
		}
		u32 x = in->a, y = in->b;
		if (L->is_const.data[x] && !L->is_const.data[y]) tg_swap(u32, x, y);
		u8 d = x64_dst(L, in->dst, RAX);
		if (L->o2) d = x64_order_operands(L, true, &x, &y, (i8)d, RAX);
		else if (!L->is_const.data[y] && L->reg.data[y] == (i8)d) tg_swap(u32, x, y);
		if (x64_imm(L, y, s, &imm)) {
			// imul d, x, imm
			bool imm8 = imm >= -128 && imm <= 127;
			x64_enc(a, x64_size_flags(s), imm8 ? 0x6B : 0x69, d, x64_opnd(L, x, d, s), imm8 ? 1 : 4);
			if (imm8) tg_b(a, (u8)(i8)imm);
			else       tg_u32(a, (u32)imm);
		} else {
			x64_get(L, d, x, s, tgExt_None);
			x64_imul_r_rm(a, s, d, x64_opnd(L, y, RCX, s));
		}
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_SDiv:
	case tgOp_SRem:
	case tgOp_UDiv:
	case tgOp_URem: {
		bool sgn = in->op == tgOp_SDiv || in->op == tgOp_SRem;
		tgExtKind ext = sgn ? tgExt_Sign : tgExt_Zero;
		i32 s = tg_max(size, 4);
		x64_get(L, RAX, in->a, size, ext);
		u8 rb = x64_src(L, in->b, RCX, size, ext);
		if (sgn) {
			x64_sign_extend_rdx(a, s);
			x64_grp3(a, 7, s, x64_r(rb));
		} else {
			x64_alu_r_rm(a, ALU_XOR, 4, RDX, x64_r(RDX));
			x64_grp3(a, 6, s, x64_r(rb));
		}
		bool rem = in->op == tgOp_SRem || in->op == tgOp_URem;
		x64_put(L, in->dst, rem ? RDX : RAX);
		break;
	}
	case tgOp_Shl:
	case tgOp_LShr:
	case tgOp_AShr: {
		i32 s = tg_max(size, 4);
		u8 n = in->op == tgOp_Shl ? 4 : (in->op == tgOp_LShr ? 5 : 7);
		tgExtKind ext = in->op == tgOp_AShr ? tgExt_Sign : in->op == tgOp_LShr ? tgExt_Zero : tgExt_None;
		u8 d = x64_dst(L, in->dst, RAX);
		if (x64_is_const(L, in->b, &k)) {
			x64_get(L, d, in->a, size, ext);
			// the cpu masks an immediate count like it masks cl
			x64_shift_imm(a, n, s, x64_r(d), (u8)k);
		} else {
			x64_get(L, RCX, in->b, 8, tgExt_None);
			x64_get(L, d, in->a, size, ext);
			x64_shift_cl(a, n, s, x64_r(d));
		}
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_FAdd:
	case tgOp_FSub:
	case tgOp_FMul:
	case tgOp_FDiv: {
		x64SseOp op = SSE_ADD;
		switch (in->op) {
		case tgOp_FAdd: op = SSE_ADD; break;
		case tgOp_FSub: op = SSE_SUB; break;
		case tgOp_FMul: op = SSE_MUL; break;
		case tgOp_FDiv: op = SSE_DIV; break;
		}
		bool commutes = in->op == tgOp_FAdd || in->op == tgOp_FMul;
		u32 x = in->a, y = in->b;
		u8 d = x64_dstf(L, in->dst, X64_F0);
		if (L->o2) {
			d = x64_order_operands(L, commutes, &x, &y, (i8)(TG_FREG + d), X64_F0);
		} else if (!L->is_const.data[y] && L->reg.data[y] == (i8)(TG_FREG + d)) {
			if (commutes) tg_swap(u32, x, y);
			else          d = X64_F0;
		}
		x64_getf(L, d, x, size);
		x64_sse_scalar(a, op, size, d, x64_opndf(L, y, X64_F1, size));
		x64_putf(L, in->dst, d, size);
		break;
	}
	case tgOp_Sqrt: {
		u8 d = x64_dstf(L, in->dst, X64_F0);
		x64_sse_scalar(a, SSE_SQRT, size, d, x64_opndf(L, in->a, X64_F1, size));
		x64_putf(L, in->dst, d, size);
		break;
	}
	case tgOp_Fma:
		x64_getf(L, X64_F0, in->a, size);
		x64_getf(L, X64_F1, in->b, size);
		x64_vfmadd213_s(a, size, X64_F0, X64_F1, x64_opndf(L, in->c, X64_F2, size));
		x64_putf(L, in->dst, X64_F0, size);
		break;
	case tgOp_Neg:
	case tgOp_Not: {
		u8 d = x64_dst(L, in->dst, RAX);
		x64_get(L, d, in->a, size, tgExt_None);
		x64_grp3(a, in->op == tgOp_Neg ? 3 : 2, tg_max(size, 4), x64_r(d));
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_FNeg: {
		u8 d = x64_dstf(L, in->dst, X64_F0);
		x64_getf(L, d, in->a, size);
		x64_mov_r_imm(a, RAX, size == 4 ? 0x80000000ull : 0x8000000000000000ull);
		x64_movd_x_rm(a, 8, X64_F1, x64_r(RAX));
		x64_xorps(a, d, X64_F1);
		x64_putf(L, in->dst, d, size);
		break;
	}
	case tgOp_ICmp: {
		tgCond c = (tgCond)in->aux;
		if (in->a == L->flags_vreg) {
			// a test against zero of the compare that set the flags
			TG_ASSERT(c == tgCond_EQ || c == tgCond_NE);
			x64CC cc = c == tgCond_NE ? L->flags_cc : (x64CC)(L->flags_cc ^ 1);
			L->flags_vreg = 0;
			x64_compare_result(L, in, cc);
			break;
		}
		if (x64_imm(L, in->b, size, &imm)) {
			x64Opnd ra = x64_opnd(L, in->a, RAX, size);
			// a test against itself gives the flags of a compare with 0
			if (L->o2 && !ra.is_mem && x64_ext_value(imm, size, tgExt_Zero) == 0) x64_test_rm_r(a, size, ra, ra.reg);
			else x64_alu_rm_imm(a, ALU_CMP, size, ra, imm);
		} else if (x64_folded(L, in->a)) {
			u8 rb = x64_src(L, in->b, RCX, size, tgExt_None);
			x64_alu_rm_r(a, ALU_CMP, size, x64_opnd(L, in->a, RAX, size), rb);
		} else {
			u8 ra = x64_src(L, in->a, RAX, size, tgExt_None);
			x64_alu_r_rm(a, ALU_CMP, size, ra, x64_opnd(L, in->b, RCX, size));
		}
		x64_compare_result(L, in, x64_cc_for(c));
		break;
	}
	case tgOp_FCmp: {
		tgCond c = (tgCond)in->aux;
		u32 x = in->a;
		u32 y = in->b;
		if (c == tgCond_FLT || c == tgCond_FLE) {
			// a < b  <=>  b > a
			x = in->b;
			y = in->a;
		}
		u8 rx = x64_srcf(L, x, X64_F0, size);
		x64_ucomis(a, size, rx, x64_opndf(L, y, X64_F1, size));
		switch (c) {
		case tgCond_FGT:
		case tgCond_FLT:
			x64_compare_result(L, in, CC_A);
			break;
		case tgCond_FGE:
		case tgCond_FLE:
			x64_compare_result(L, in, CC_AE);
			break;
		case tgCond_FEQ:
		case tgCond_FNE: {
			TG_ASSERT(!L->fuse);
			bool eq = c == tgCond_FEQ;
			// unordered sets the parity flag
			x64_setcc(a, eq ? CC_E : CC_NE, RAX);
			x64_setcc(a, eq ? CC_NP : CC_P, RCX);
			x64_alu_r_rm(a, eq ? ALU_AND : ALU_OR, 1, RAX, x64_r(RCX));
			x64_load_ext(a, 1, false, RAX, x64_r(RAX));
			x64_put(L, in->dst, RAX);
			break;
		}
		default:
			TG_PANIC("bad float cond");
		}
		break;
	}
	case tgOp_Zext:
	case tgOp_Sext: {
		tgType src = (tgType)in->aux;
		u8 d = x64_dst(L, in->dst, RAX);
		x64_put(L, in->dst, x64_src(L, in->a, d, tg_type_size(src), in->op == tgOp_Sext ? tgExt_Sign : tgExt_Zero));
		break;
	}
	case tgOp_SIToF: {
		tgType src = (tgType)in->aux;
		u8 r = x64_src(L, in->a, RAX, tg_type_size(src), tgExt_Sign);
		u8 d = x64_dstf(L, in->dst, X64_F0);
		x64_cvtsi2f(a, size, 8, d, x64_r(r));
		x64_putf(L, in->dst, d, size);
		break;
	}
	case tgOp_UIToF: {
		tgType src = (tgType)in->aux;
		i32 ss = tg_type_size(src);
		u8 d = x64_dstf(L, in->dst, X64_F0);
		x64_get(L, RAX, in->a, ss, tgExt_Zero);
		if (ss < 8) {
			x64_cvtsi2f(a, size, 8, d, x64_r(RAX));
		} else {
			x64_test_rm_r(a, 8, x64_r(RAX), RAX);
			i64 j_neg = x64_jcc32(a, CC_S);
			x64_cvtsi2f(a, size, 8, d, x64_r(RAX));
			i64 j_done = x64_jmp32(a);
			x64_patch_rel32(a, j_neg, tg_pos(a));
			// halve it keeping the low bit for the rounding, convert, double
			x64_mov_r_rm(a, 8, RCX, x64_r(RAX));
			x64_shift_imm(a, 5, 8, x64_r(RCX), 1);
			x64_alu_rm_imm(a, ALU_AND, 4, x64_r(RAX), 1);
			x64_alu_r_rm(a, ALU_OR, 8, RCX, x64_r(RAX));
			x64_cvtsi2f(a, size, 8, d, x64_r(RCX));
			x64_sse_scalar(a, SSE_ADD, size, d, x64_r(d));
			x64_patch_rel32(a, j_done, tg_pos(a));
		}
		x64_putf(L, in->dst, d, size);
		break;
	}
	case tgOp_FToSI: {
		i32 fs = tg_type_size((tgType)in->aux);
		u8 d = x64_dst(L, in->dst, RAX);
		x64_cvttf2si(a, fs, size >= 8 ? 8 : 4, d, x64_opndf(L, in->a, X64_F0, fs));
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_FToUI: {
		i32 fs = tg_type_size((tgType)in->aux);
		x64_getf(L, X64_F0, in->a, fs);
		// 2^63 as a float of the source size
		if (fs == 4) {
			x64_mov_r_imm(a, RAX, 0x5f000000ull);
			x64_movd_x_rm(a, 4, X64_F1, x64_r(RAX));
		} else {
			x64_mov_r_imm(a, RAX, 0x43e0000000000000ull);
			x64_movd_x_rm(a, 8, X64_F1, x64_r(RAX));
		}
		x64_ucomis(a, fs, X64_F0, x64_r(X64_F1));
		i64 j_big = x64_jcc32(a, CC_AE);
		x64_cvttf2si(a, fs, 8, RAX, x64_r(X64_F0));
		i64 j_done = x64_jmp32(a);
		x64_patch_rel32(a, j_big, tg_pos(a));
		x64_sse_scalar(a, SSE_SUB, fs, X64_F0, x64_r(X64_F1));
		x64_cvttf2si(a, fs, 8, RAX, x64_r(X64_F0));
		x64_mov_r_imm(a, RCX, 0x8000000000000000ull);
		x64_alu_r_rm(a, ALU_XOR, 8, RAX, x64_r(RCX));
		x64_patch_rel32(a, j_done, tg_pos(a));
		x64_put(L, in->dst, RAX);
		break;
	}
	case tgOp_FExt:
	case tgOp_FTrunc: {
		bool ext = in->op == tgOp_FExt;
		u8 d = x64_dstf(L, in->dst, X64_F0);
		// cvtss2sd or cvtsd2ss
		x64_sse_scalar(a, SSE_CVT, ext ? 4 : 8, d, x64_opndf(L, in->a, X64_F1, ext ? 4 : 8));
		x64_putf(L, in->dst, d, ext ? 8 : 4);
		break;
	}
	case tgOp_Select: {
		x64CC cc = CC_NE;
		if (in->a == L->flags_vreg) {
			cc = L->flags_cc;
			L->flags_vreg = 0;
		} else {
			x64_test_bool(L, in->a);
		}
		// nothing below changes the flags: plain movs and cmov
		L->keep_flags = true;
		bool fp = tg_type_is_float(in->type);
		u8 d = fp ? RAX : x64_dst(L, in->dst, RAX);
		if (!L->is_const.data[in->b] && L->reg.data[in->b] == (i8)d) d = RAX;
		x64Opnd rb = x64_opnd(L, in->b, RCX, 8);
		x64_get(L, d, in->c, 8, tgExt_None);
		x64_cmov(a, cc, 8, d, rb);
		L->keep_flags = false;
		x64_put(L, in->dst, d);
		break;
	}

	case tgOp_MemCopy:
	case tgOp_MemMove: {
		i64 n = in->imm;
		if (n <= X64_INLINE_COPY) {
			u8 dst = x64_src(L, in->a, R10, 8, tgExt_None);
			u8 src = x64_src(L, in->b, R11, 8, tgExt_None);
			x64_copy_small(L, x64_m(dst, 0), x64_m(src, 0), n);
		} else {
			x64_get(L, RDX, in->b, 8, tgExt_None);
			x64_get(L, RAX, in->a, 8, tgExt_None);
			x64_mov_r_imm(a, RCX, (u64)n);
			x64_call_sym(a, x64_lower_helper(L, false));
		}
		break;
	}
	case tgOp_MemZero: {
		i64 n = in->imm;
		if (n <= 64) {
			x64Opnd m = x64_mem_base(L, in->mem, R11);
			x64_alu_r_rm(a, ALU_XOR, 4, RAX, x64_r(RAX));
			i64 off = 0;
			while (off < n) {
				i64 rem = n - off;
				i32 c = rem >= 8 ? 8 : rem >= 4 ? 4 : rem >= 2 ? 2 : 1;
				x64Opnd mm = m;
				mm.disp += (i32)off;
				x64_mov_rm_r(a, c, mm, RAX);
				off += c;
			}
		} else {
			x64_lea(a, RDX, x64_mem_opnd(L, in->mem, R11));
			x64_alu_r_rm(a, ALU_XOR, 4, RAX, x64_r(RAX));
			x64_mov_r_imm(a, RCX, (u64)n);
			x64_call_sym(a, x64_lower_helper(L, true));
		}
		break;
	}
	case tgOp_MemCopyDyn:
	case tgOp_MemMoveDyn:
		x64_get(L, RCX, in->c, 8, tgExt_None);
		x64_get(L, RDX, in->b, 8, tgExt_None);
		x64_get(L, RAX, in->a, 8, tgExt_None);
		x64_call_sym(a, x64_lower_helper(L, false));
		break;
	case tgOp_MemSetDyn:
		x64_get(L, RCX, in->c, 8, tgExt_None);
		x64_get(L, RDX, in->a, 8, tgExt_None);
		x64_get(L, RAX, in->b, 1, tgExt_None);
		x64_call_sym(a, x64_lower_helper(L, true));
		break;
	case tgOp_Call:
		x64_lower_call(L, &p->calls.data[(isize)in->imm], false);
		break;
	case tgOp_Jump:
		x64_jump(L, (i32)in->imm);
		break;
	case tgOp_Branch: {
		i32 t = (i32)in->imm;
		i32 f = (i32)in->c;
		if (in->a == L->flags_vreg) {
			L->flags_vreg = 0;
			x64_branch(L, L->flags_cc, t, f);
		} else if (x64_is_const(L, in->a, &k)) {
			i32 to = x64_target(L, (k & 0xff) ? t : f);
			if (to != L->next_block) x64_jump(L, to);
		} else {
			x64_test_bool(L, in->a);
			x64_branch(L, CC_NE, t, f);
		}
		break;
	}
	case tgOp_Ret:
		x64_lower_call(L, &p->calls.data[(isize)in->imm], true);
		x64_epilogue(L);
		break;
	case tgOp_Unreachable:
	case tgOp_Trap:
		x64_ud2(a);
		break;
	case tgOp_DebugTrap:
		x64_int3(a);
		break;
	case tgOp_AtomicFence:
		x64_mfence(a);
		break;
	case tgOp_CpuRelax:
		x64_pause(a);
		break;
	case tgOp_ReadCycleCounter:
		x64_rdtsc(a);
		x64_shift_imm(a, 4, 8, x64_r(RDX), 32);
		x64_alu_r_rm(a, ALU_OR, 8, RAX, x64_r(RDX));
		x64_put(L, in->dst, RAX);
		break;
	case tgOp_StackPointer:
		x64_put(L, in->dst, RSP);
		break;
	case tgOp_StackRestore: {
		// the value is an earlier rsp: the allocas since then are freed, and the
		// outgoing argument area stays below rsp as the prologue left it
		u8 r = x64_src(L, in->a, RAX, 8, tgExt_None);
		x64_mov_r_rm(a, 8, RSP, x64_r(r));
		break;
	}
	case tgOp_FrameAddress:
		x64_put(L, in->dst, RBP);
		break;
	case tgOp_ReturnAddress: {
		u8 d = x64_dst(L, in->dst, RAX);
		if (in->imm) {
			x64_lea(a, d, x64_m(RBP, L->incoming_base - 8));
		} else {
			x64_mov_r_rm(a, 8, d, x64_m(RBP, L->incoming_base - 8));
		}
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_AtomicRmw: {
		tgRmwOp op = (tgRmwOp)in->aux;
		x64_get(L, RCX, in->a, size, tgExt_None);
		x64Opnd m = x64_mem_base(L, in->mem, R11);
		switch (op) {
		case tgRmw_Xchg:
			x64_enc(a, x64_size_flags(size), size == 1 ? 0x86 : 0x87, RCX, m, 0);
			x64_mov_r_rm(a, 8, RAX, x64_r(RCX));
			break;
		case tgRmw_Add:
		case tgRmw_Sub:
			if (op == tgRmw_Sub) x64_grp3(a, 3, size, x64_r(RCX));
			x64_enc(a, x64_size_flags(size)|X64_LOCK|X64_0F, size == 1 ? 0xC0 : 0xC1, RCX, m, 0);
			x64_mov_r_rm(a, 8, RAX, x64_r(RCX));
			break;
		default: {
			// cmpxchg loop
			x64_mov_r_rm(a, size, RAX, m);
			i64 loop = tg_pos(a);
			x64_mov_r_rm(a, 8, RDX, x64_r(RAX));
			switch (op) {
			case tgRmw_And:  x64_alu_r_rm(a, ALU_AND, 8, RDX, x64_r(RCX)); break;
			case tgRmw_Or:   x64_alu_r_rm(a, ALU_OR,  8, RDX, x64_r(RCX)); break;
			case tgRmw_Xor:  x64_alu_r_rm(a, ALU_XOR, 8, RDX, x64_r(RCX)); break;
			case tgRmw_Nand: x64_alu_r_rm(a, ALU_AND, 8, RDX, x64_r(RCX)); x64_grp3(a, 2, 8, x64_r(RDX)); break;
			}
			x64_enc(a, x64_size_flags(size)|X64_LOCK|X64_0F, size == 1 ? 0xB0 : 0xB1, RDX, m, 0);
			i64 j = x64_jcc32(a, CC_NE);
			x64_patch_rel32(a, j, loop);
			break;
		}
		}
		x64_put(L, in->dst, RAX);
		break;
	}
	case tgOp_AtomicCas: {
		x64_get(L, RAX, in->a, size, tgExt_None);
		x64_get(L, RCX, in->b, size, tgExt_None);
		x64Opnd m = x64_mem_opnd(L, in->mem, R11);
		x64_enc(a, x64_size_flags(size)|X64_LOCK|X64_0F, size == 1 ? 0xB0 : 0xB1, RCX, m, 0);
		x64_setcc(a, CC_E, RDX);
		x64_load_ext(a, 1, false, RDX, x64_r(RDX));
		x64_put(L, in->dst, RAX);
		x64_put(L, in->c, RDX);
		break;
	}
	case tgOp_Cpuid:
	case tgOp_Xgetbv: {
		bool cpuid = in->op == tgOp_Cpuid;
		// the address before cpuid writes rbx, which may hold its base
		x64_lea(a, R11, x64_mem_opnd(L, in->mem, R11));
		x64_get(L, cpuid ? RAX : RCX, in->a, 4, tgExt_None);
		if (cpuid) {
			x64_get(L, RCX, in->b, 4, tgExt_None);
			x64_mov_r_rm(a, 8, R10, x64_r(RBX)); // rbx is callee saved
			tg_b(a, 0x0F); tg_b(a, 0xA2);
		} else {
			tg_b(a, 0x0F); tg_b(a, 0x01); tg_b(a, 0xD0);
		}
		u8 const regs[4] = {RAX, (u8)(cpuid ? RBX : RDX), RCX, RDX};
		for (i32 i = 0; i < (cpuid ? 4 : 2); i++) {
			x64_mov_rm_r(a, 4, x64_m(R11, 4*i), regs[i]);
		}
		if (cpuid) {
			x64_mov_r_rm(a, 8, RBX, x64_r(R10));
		}
		break;
	}
	case tgOp_Vec128: {
		x64VecIntrinsic const *e = &x64_vec_intrinsics[in->aux];
		if (e->form == x64VecForm_Rdtscp) {
			x64_rdtscp(a);
			x64_shift_imm(a, 4, 8, x64_r(RDX), 32);
			x64_alu_r_rm(a, ALU_OR, 8, RAX, x64_r(RDX));
			x64_mov_rm_r(a, 8, x64_mem_opnd(L, in->mem, R11), RAX);
			x64_mov_rm_r(a, 4, x64_mem_opnd(L, tg_mem_offset(in->mem, 8), R11), RCX);
			break;
		}
		u8 const xmm1 = X64_F1, xmm2 = X64_F2;
		x64_get(L, RAX, in->a, 8, tgExt_None);
		x64_movups_x_m(a, xmm1, x64_m(RAX, 0));
		if (e->form == x64VecForm_ShiftImm) {
			x64_enc(a, e->flags, e->opcode, e->ext, x64_r(xmm1), 1);
		} else if (e->form == x64VecForm_ToGpr) {
			x64_enc(a, e->flags, e->opcode, RAX, x64_r(xmm1), 0);
			x64_mov_rm_r(a, (e->flags & X64_W) ? 8 : 4, x64_mem_opnd(L, in->mem, R11), RAX);
			break;
		} else if (e->form == x64VecForm_Flags) {
			x64_get(L, RAX, in->b, 8, tgExt_None);
			x64_movups_x_m(a, xmm2, x64_m(RAX, 0));
			bool swap = (e->ext & x64VecCond_Swap) != 0;
			x64_enc(a, e->flags, e->opcode, swap ? xmm2 : xmm1, x64_r(swap ? xmm1 : xmm2), 0);
			x64_setcc(a, (x64CC)(e->ext & 0xF), RAX);
			if (e->ext & (x64VecCond_AndNP|x64VecCond_OrP)) {
				x64_setcc(a, (e->ext & x64VecCond_AndNP) ? CC_NP : CC_P, RCX);
				x64_alu_r_rm(a, (e->ext & x64VecCond_AndNP) ? ALU_AND : ALU_OR, 1, RAX, x64_r(RCX));
			}
			x64_load_ext(a, 1, false, RAX, x64_r(RAX));
			x64_mov_rm_r(a, 4, x64_mem_opnd(L, in->mem, R11), RAX);
			break;
		} else {
			x64_get(L, RAX, in->b, 8, tgExt_None);
			x64_movups_x_m(a, xmm2, x64_m(RAX, 0));
			if (e->form == x64VecForm_Xmm0) {
				x64_get(L, RAX, in->c, 8, tgExt_None);
				x64_movups_x_m(a, 0, x64_m(RAX, 0));
			}
			x64_enc(a, e->flags, e->opcode, xmm1, x64_r(xmm2), e->imm ? 1 : 0);
		}
		if (e->imm) tg_b(a, (u8)in->imm);
		x64_movups_m_x(a, x64_mem_opnd(L, in->mem, R11), xmm1);
		break;
	}
	case tgOp_X87:
		x64_lower_x87(L, in);
		break;
	case tgOp_TlsAddr: {
		if (tg_is_darwin(L->p->m)) {
			// mov rdi, [rip + sym@TLVP]; call [rdi], the descriptor's getter returns the address in rax
			x64_enc(a, X64_W, 0x8B, RDI, x64_m_sym((i32)in->imm, 0, tgReloc_TLV), 0);
			x64_call_rm(a, x64_m(RDI, 0));
			x64_put(L, in->dst, RAX);
			break;
		}
		// the exact general dynamic sequence, which the linker may rewrite into a cheaper model
		tg_b(a, 0x66);
		x64_enc(a, X64_W, 0x8D, RDI, x64_m_sym((i32)in->imm, 0, tgReloc_TLSGD), 0);
		tg_b(a, 0x66);
		tg_b(a, 0x66);
		tg_b(a, 0x48);
		x64_call_sym(a, tg_lower_symbol(L->p->m, L->out, tg_str_lit("__tls_get_addr"), 0, 0));
		x64_put(L, in->dst, RAX);
		break;
	}
	case tgOp_Valgrind:
		x64_get(L, RDX, in->a, 8, tgExt_None);
		x64_get(L, RAX, in->b, 8, tgExt_None);
		// the magic preamble rotates rdi by 128 bits in total, then xchg rbx, rbx
		x64_shift_imm(a, 0, 8, x64_r(RDI), 3);
		x64_shift_imm(a, 0, 8, x64_r(RDI), 13);
		x64_shift_imm(a, 0, 8, x64_r(RDI), 61);
		x64_shift_imm(a, 0, 8, x64_r(RDI), 51);
		x64_enc(a, X64_W, 0x87, RBX, x64_r(RBX), 0);
		x64_put(L, in->dst, RDX);
		break;
	case tgOp_Alloca: {
		// the block goes above the outgoing argument area, which moves down with rsp
		// with over-aligned stack arguments rsp keeps their alignment, see the prologue
		i32 sp_align = tg_max(16, L->p->call_align);
		i32 args_area = (i32)tg_round_up(L->max_call_stack, sp_align);
		x64Opnd n = x64_opnd(L, in->a, RAX, 8);
		x64_lea(a, RCX, x64_m(RSP, args_area));
		x64_alu_r_rm(a, ALU_SUB, 8, RCX, n);
		x64_alu_rm_imm(a, ALU_AND, 8, x64_r(RCX), -(i32)tg_max(in->imm, (i64)sp_align));
		if (tg_is_windows(L->p->m)) {
			// Win64 commits the stack a guard page at a time: touch every page down to the new rsp, like __chkstk
			// lea r10, [rcx-args_area]; mov r11, rsp; 1: sub r11, 4096; cmp r11, r10; jb 2f; test [r11], r11; jmp 1b; 2:
			x64_lea(a, R10, x64_m(RCX, -args_area));
			x64_mov_r_rm(a, 8, R11, x64_r(RSP));
			i64 loop = tg_pos(a);
			x64_alu_rm_imm(a, ALU_SUB, 8, x64_r(R11), 4096);
			x64_alu_r_rm(a, ALU_CMP, 8, R11, x64_r(R10));
			i64 done = x64_jcc32(a, CC_B);
			x64_test_rm_r(a, 8, x64_m(R11, 0), R11);
			x64_patch_rel32(a, x64_jmp32(a), loop);
			x64_patch_rel32(a, done, tg_pos(a));
			x64_test_rm_r(a, 8, x64_m(R10, 0), R10); // probe the final target page
		}
		x64_lea(a, RSP, x64_m(RCX, -args_area));
		x64_put(L, in->dst, RCX);
		break;
	}
	case tgOp_MulHiU:
		x64_get(L, RAX, in->a, 8, tgExt_None);
		x64_grp3(a, 4, 8, x64_opnd(L, in->b, RCX, 8)); // mul: rdx:rax
		x64_put(L, in->dst, RDX);
		break;
	case tgOp_AddOvf:
	case tgOp_SubOvf:
	case tgOp_MulOvf: {
		// OF for signed, CF for unsigned: a borrow on sub, the high half on mul
		bool sgn = in->aux != 0;
		TG_ASSERT(size >= 4);
		x64_get(L, RAX, in->a, size, tgExt_None);
		x64Opnd rb = x64_opnd(L, in->b, RCX, size);
		if (in->op != tgOp_MulOvf) x64_alu_r_rm(a, in->op == tgOp_AddOvf ? ALU_ADD : ALU_SUB, size, RAX, rb);
		else if (sgn) x64_imul_r_rm(a, size, RAX, rb);
		else x64_grp3(a, 4, size, rb); // mul: rdx:rax
		x64_put(L, in->dst, RAX); // a mov, the flags stay
		x64_flags_result(L, in->c, sgn ? CC_O : CC_B);
		break;
	}
	case tgOp_Syscall: {
		tgCall const *c = &p->calls.data[(isize)in->imm];
		x64_lower_call(L, c, true);
		x64_syscall(a);
		x64_put(L, c->result_vreg, RAX);
		break;
	}
	case tgOp_Bswap: {
		u8 d = x64_dst(L, in->dst, RAX);
		x64_get(L, d, in->a, size, tgExt_None);
		if (size == 2) {
			x64_shift_imm(a, 0, 2, x64_r(d), 8); // rol ax, 8
		} else if (size > 2) {
			x64_bswap(a, size, d);
		}
		x64_put(L, in->dst, d);
		break;
	}
	case tgOp_Popcount:
		// SWAR popcount, no POPCNT needed
		x64_get(L, RAX, in->a, size, tgExt_Zero);
		x64_mov_r_rm(a, 8, RCX, x64_r(RAX));
		x64_shift_imm(a, 5, 8, x64_r(RCX), 1);
		x64_mov_r_imm(a, RDX, 0x5555555555555555ull);
		x64_alu_r_rm(a, ALU_AND, 8, RCX, x64_r(RDX));
		x64_alu_r_rm(a, ALU_SUB, 8, RAX, x64_r(RCX));
		x64_mov_r_imm(a, RDX, 0x3333333333333333ull);
		x64_mov_r_rm(a, 8, RCX, x64_r(RAX));
		x64_alu_r_rm(a, ALU_AND, 8, RCX, x64_r(RDX));
		x64_shift_imm(a, 5, 8, x64_r(RAX), 2);
		x64_alu_r_rm(a, ALU_AND, 8, RAX, x64_r(RDX));
		x64_alu_r_rm(a, ALU_ADD, 8, RAX, x64_r(RCX));
		x64_mov_r_rm(a, 8, RCX, x64_r(RAX));
		x64_shift_imm(a, 5, 8, x64_r(RCX), 4);
		x64_alu_r_rm(a, ALU_ADD, 8, RAX, x64_r(RCX));
		x64_mov_r_imm(a, RDX, 0x0F0F0F0F0F0F0F0Full);
		x64_alu_r_rm(a, ALU_AND, 8, RAX, x64_r(RDX));
		x64_mov_r_imm(a, RDX, 0x0101010101010101ull);
		x64_imul_r_rm(a, 8, RAX, x64_r(RDX));
		x64_shift_imm(a, 5, 8, x64_r(RAX), 56);
		x64_put(L, in->dst, RAX);
		break;
	case tgOp_Ctz:
	case tgOp_Clz: {
		// bsf/bsr leave the destination undefined for zero, so handle zero first
		x64_get(L, RCX, in->a, size, tgExt_Zero);
		x64_mov_r_imm(a, RAX, (u64)(8*size));
		x64_test_rm_r(a, 8, x64_r(RCX), RCX);
		i64 j_zero = x64_jcc32(a, CC_E);
		if (in->op == tgOp_Ctz) {
			x64_enc(a, X64_W|X64_0F, 0xBC, RAX, x64_r(RCX), 0); // bsf
		} else {
			x64_enc(a, X64_W|X64_0F, 0xBD, RAX, x64_r(RCX), 0); // bsr
			// clz = (size*8-1) - bsr
			x64_mov_r_imm(a, RDX, (u64)(8*size-1));
			x64_alu_r_rm(a, ALU_SUB, 8, RDX, x64_r(RAX));
			x64_mov_r_rm(a, 8, RAX, x64_r(RDX));
		}
		x64_patch_rel32(a, j_zero, tg_pos(a));
		x64_put(L, in->dst, RAX);
		break;
	}
	default:
		TG_PANIC("tg: cannot lower op");
	}
}

////////////////////////////////////////////////////////////////
// What emits code
////////////////////////////////////////////////////////////////

// Whether `in` is a compare whose result only feeds the next instruction `n` through the flags.
TG_INTERNAL bool x64_can_fuse(x64Lower *L, tgInstr const *in, tgInstr const *n) {
	u32 v = in->dst;
	if (in->op == tgOp_FCmp) {
		// equality needs the parity flag too
		tgCond c = (tgCond)in->aux;
		if (c == tgCond_FEQ || c == tgCond_FNE) return false;
	} else if (tg_op_is_ovf(in->op)) {
		v = in->c; // the overflow flag
	} else if (in->op != tgOp_ICmp) {
		return false;
	}
	if (v == 0 || L->uses.data[v] != 1 || !L->in_block.data[v]) return false;
	switch (n->op) {
	case tgOp_Branch:
	case tgOp_Select:
		return n->a == v;
	case tgOp_ICmp: {
		i64 k = 0;
		tgCond c = (tgCond)n->aux;
		return n->a == v && (c == tgCond_EQ || c == tgCond_NE) &&
		       x64_is_const(L, n->b, &k) && x64_ext_value(k, tg_type_size(n->type), tgExt_Zero) == 0;
	}
	}
	return false;
}

// constants materialized at their uses, folded instructions and unread pure values emit nothing
TG_INTERNAL bool x64_skipped(x64Lower *L, tgInstr const *n) {
	if (n->op == tgOp_IConst && n->dst != 0 && L->is_const.data[n->dst]) return true;
	if (x64_folded(L, n->dst)) return true;
	return n->dst != 0 && L->uses.data[n->dst] == 0 && tg_op_is_pure(n->op);
}

// the next instruction that emits code
TG_INTERNAL isize x64_next_code(x64Lower *L, tgBlock *b, isize i) {
	for (isize j = i+1; j < b->instrs.count; j++) {
		tgInstr const *n = &b->instrs.data[j];
		if (n->op == tgOp_Loc || n->op == tgOp_Scope || n->op == tgOp_Nop || x64_skipped(L, n)) continue;
		return j;
	}
	return -1;
}

////////////////////////////////////////////////////////////////
// O2: folding instructions into the one that reads them
////////////////////////////////////////////////////////////////

// x86 instructions take [base + index*scale + disp] and a memory operand. x64_fold_proc marks the
// adds, shifts and loads that such an operand of a later instruction of their block computes, so
// they emit nothing. The registers are given already: their operands are then read later than the
// allocator saw, which is right as long as nothing in between writes them.

// How far apart the two instructions may be, to keep the pass linear.
enum { X64_FOLD_REACH = 32 };
// Address displacements stay below this, so that sums of a few fit an i32 with a frame offset.
enum { X64_FOLD_DISP = 1 << 28 };

// Where the value of v is: a register or a slot, 0 when it is computed at each use.
TG_INTERNAL i32 x64_home(x64Lower *L, u32 v) {
	if (v == 0 || L->is_const.data[v] || L->remat.data[v]) return 0;
	return L->reg.data[v] != TG_NOREG ? 1 + L->reg.data[v] : L->slot.data[v];
}

// Whether instruction j of b may read the homes h1 and h2 instead of instruction i, and with
// `load` also memory.
TG_INTERNAL bool x64_can_delay(x64Lower *L, tgBlock *b, isize i, isize j, i32 h1, i32 h2, bool load) {
	if (j - i > X64_FOLD_REACH) return false;
	for (isize k = i+1; k < j; k++) {
		tgInstr const *n = &b->instrs.data[k];
		if (n->op == tgOp_Nop || n->op == tgOp_Loc || n->op == tgOp_Scope || x64_skipped(L, n)) continue;
		i32 w = x64_home(L, n->dst), w2 = 0;
		if (n->op == tgOp_Load) {
			if (load && (n->flags & tgInstrFlag_Volatile)) return false;
		} else if (n->op == tgOp_Store) {
			i8 lr = n->mem.kind == tgMem_Local ? L->local_reg.data[n->mem.base] : TG_NOREG;
			if (lr >= 0)   w = 1 + lr;
			else if (load) return false;
		} else if (tg_op_is_ovf(n->op)) {
			w2 = x64_home(L, n->c);
		} else if (!tg_op_is_pure(n->op)) {
			return false;
		}
		if (w != 0 && (w == h1 || w == h2)) return false;
		if (w2 != 0 && (w2 == h1 || w2 == h2)) return false;
	}
	return true;
}

// The state of the pass: at[v] is the place in its block of the instruction defining v.
typedef struct x64Fold {
	x64Lower * L;
	tgBlock *  b;
	tgI32Array at;
} x64Fold;

// Whether only a later instruction of its block reads v, so v may be folded into it.
TG_INTERNAL bool x64_fold_single(x64Lower *L, u32 v) {
	return v != 0 && L->uses.data[v] == 1 && L->in_block.data[v] && !L->is_const.data[v] && !L->remat.data[v];
}

// v as a term of an address that instruction j computes: what its own instruction computes when
// that can fold (then *folded is set), else v itself.
TG_INTERNAL x64Amode x64_fold_term(x64Fold *F, u32 v, isize j, bool may_fold, bool *folded) {
	x64Lower *L = F->L;
	*folded = false;
	if (may_fold && x64_fold_single(L, v) && L->am.data[v].ok) {
		x64Amode const *am = &L->am.data[v];
		if (x64_can_delay(L, F->b, F->at.data[v], j, x64_home(L, am->b), x64_home(L, am->x), false)) {
			*folded = true;
			return *am;
		}
	}
	x64Amode r;
	memset(&r, 0, sizeof(r));
	r.b = v;
	r.ok = true;
	return r;
}

// The sum of two addresses and k, if it is one: at most two registers, one of them scaled.
TG_INTERNAL bool x64_amode_add(x64Amode const *p, x64Amode const *q, i64 k, x64Amode *out) {
	u32 v[4];
	u8  s[4];
	i32 n = 0;
	x64Amode const *t[2] = {p, q};
	memset(out, 0, sizeof(*out));
	for (i32 i = 0; i < 2; i++) {
		if (t[i] == NULL) continue;
		k += t[i]->d;
		if (t[i]->b != 0) { v[n] = t[i]->b; s[n++] = 1; }
		if (t[i]->s != 0) { v[n] = t[i]->x; s[n++] = t[i]->s; }
	}
	if (k <= -X64_FOLD_DISP || k >= X64_FOLD_DISP || n == 0 || n > 2) return false;
	out->d = (i32)k;
	out->ok = true;
	if (n == 1 && s[0] == 2) { // x + x needs no 4 byte displacement
		v[1] = v[0];
		s[0] = s[1] = 1;
		n = 2;
	}
	if (n == 1) {
		if (s[0] != 1) return false; // an index without a base
		out->b = v[0];
		return true;
	}
	i32 base = s[0] == 1 ? 0 : 1;
	if (s[base] != 1) return false;
	out->b = v[base];
	out->x = v[1-base];
	out->s = s[1-base];
	return true;
}

TG_INTERNAL void x64_fold_mark(x64Lower *L, u32 v) {
	L->fold.data[v] = 1;
	if (L->am.data[v].ok && L->am.data[v].inner != 0) L->fold.data[L->am.data[v].inner] = 1;
}

// The address of the add `in`, a + b, or a + k when b is 0. Folds what it can of the operands.
TG_INTERNAL void x64_fold_add(x64Fold *F, tgInstr const *in, isize j, u32 a, u32 b, i64 k) {
	x64Lower *L = F->L;
	for (i32 m = 3; m >= 0; m--) {
		if (b == 0 && (m & 2)) continue;
		bool fa = false, fb = false;
		x64Amode r, ta, tb;
		memset(&tb, 0, sizeof(tb));
		ta = x64_fold_term(F, a, j, (m & 1) != 0, &fa);
		if (b != 0) tb = x64_fold_term(F, b, j, (m & 2) != 0, &fb);
		if (fa != ((m & 1) != 0) || fb != ((m & 2) != 0)) continue;
		if (!x64_amode_add(&ta, b != 0 ? &tb : NULL, k, &r)) continue;
		r.lea = fa || fb;
		if (fa) x64_fold_mark(L, a);
		if (fb) x64_fold_mark(L, b);
		L->am.data[in->dst] = r;
		return;
	}
}

// Folds the address in `m` that instruction j accesses.
TG_INTERNAL void x64_fold_mem(x64Fold *F, tgMem const *m, isize j) {
	if (m->kind != tgMem_Reg) return;
	bool folded = false;
	x64Amode am = x64_fold_term(F, m->base, j, true, &folded), sum;
	if (folded && am.b != 0 && x64_amode_add(&am, NULL, m->offset, &sum)) x64_fold_mark(F->L, m->base);
}

TG_INTERNAL bool x64_same_mem(tgMem const *x, tgMem const *y) {
	return x->kind == y->kind && x->base == y->base && x->offset == y->offset;
}

// Folds the load of v, of `size` bytes, into instruction j, if it can.
TG_INTERNAL bool x64_fold_load(x64Fold *F, u32 v, isize j, i32 size) {
	x64Lower *L = F->L;
	if (!x64_fold_single(L, v)) return false;
	isize i = F->at.data[v];
	tgInstr const *def = L->def.data[v];
	if (def == NULL || def->dst != v) return false; // a second result, as of tgOp_AddOvf
	if (def->op != tgOp_Load || (def->flags & tgInstrFlag_Volatile) || tg_type_size(def->type) != size) return false;
	i32 h1 = 0, h2 = 0;
	if (def->mem.kind == tgMem_Local && L->local_reg.data[def->mem.base] >= 0) return false;
	if (def->mem.kind == tgMem_Reg) {
		u32 base = def->mem.base;
		h1 = x64_home(L, x64_folded(L, base) ? L->am.data[base].b : base);
		if (x64_folded(L, base)) h2 = x64_home(L, L->am.data[base].x);
	}
	if (!x64_can_delay(L, F->b, i, j, h1, h2, true)) return false;
	// right after a store or call that leaves the value in a register, the load takes it from there
	for (isize k = i-1; k >= 0; k--) {
		tgInstr const *n = &F->b->instrs.data[k];
		if (n->op == tgOp_Nop || n->op == tgOp_Loc || n->op == tgOp_Scope || x64_skipped(L, n)) continue;
		if (n->op == tgOp_Store && x64_same_mem(&n->mem, &def->mem)) return false;
		if (n->op == tgOp_Call) {
			tgCall const *c = &L->p->calls.data[(isize)n->imm];
			if (c->rets.count == 1 && x64_same_mem(&c->rets.data[0].dst, &def->mem)) return false;
		}
		break;
	}
	L->fold.data[v] = 1;
	return true;
}

// Whether v is the address of an access soon after instruction j, which can fold the add of v.
TG_INTERNAL bool x64_is_address(x64Fold *F, u32 v, isize j) {
	if (!x64_fold_single(F->L, v)) return false;
	isize end = tg_min(F->b->instrs.count, j + X64_FOLD_REACH);
	for (isize k = j+1; k < end; k++) {
		tgInstr const *n = &F->b->instrs.data[k];
		if ((n->op == tgOp_Load || n->op == tgOp_Store) && n->mem.kind == tgMem_Reg && n->mem.base == v) return true;
	}
	return false;
}

TG_INTERNAL void x64_fold_instr(x64Fold *F, tgInstr const *in, isize j) {
	x64Lower *L = F->L;
	i32 size = tg_type_size(in->type);
	i64 k = 0;
	switch (in->op) {
	case tgOp_Load:
	case tgOp_Store:
		x64_fold_mem(F, &in->mem, j);
		break;
	case tgOp_Lea:
		x64_fold_mem(F, &in->mem, j);
		if (in->mem.kind == tgMem_Reg && !x64_folded(L, in->mem.base)) {
			x64_fold_add(F, in, j, in->mem.base, 0, in->mem.offset);
		} else if (in->mem.kind == tgMem_Reg) {
			x64_amode_add(&L->am.data[in->mem.base], NULL, in->mem.offset, &L->am.data[in->dst]);
		}
		break;
	case tgOp_Shl:
		if (x64_is_const(L, in->b, &k) && k >= 1 && k <= 3 && !L->is_const.data[in->a]) {
			x64Amode *am = &L->am.data[in->dst];
			bool folded = false;
			x64Amode t = x64_fold_term(F, in->a, j, true, &folded);
			am->ok = true;
			am->x = in->a;
			am->s = (u8)(1 << k);
			if (folded && !t.lea && t.b != 0 && t.s == 0 && t.d > -(X64_FOLD_DISP >> 3) && t.d < (X64_FOLD_DISP >> 3)) {
				// (i + c) << k is i << k plus a constant
				am->x = t.b;
				am->d = t.d * am->s;
				am->inner = in->a;
			}
		}
		break;
	case tgOp_Add:
	case tgOp_Sub: {
		bool ka = L->is_const.data[in->a] != 0, kb = L->is_const.data[in->b] != 0;
		if (!ka && x64_is_const(L, in->b, &k)) {
			if (k > -X64_FOLD_DISP && k < X64_FOLD_DISP) x64_fold_add(F, in, j, in->a, 0, in->op == tgOp_Add ? k : -k);
			break;
		}
		if (in->op == tgOp_Add && !kb && x64_is_const(L, in->a, &k)) {
			if (k > -X64_FOLD_DISP && k < X64_FOLD_DISP) x64_fold_add(F, in, j, in->b, 0, k);
			break;
		}
		if (ka || kb) break;
		if (in->op == tgOp_Add) {
			x64_fold_add(F, in, j, in->a, in->b, 0);
			if (L->am.data[in->dst].lea || x64_is_address(F, in->dst, j)) break;
		}
		if (size >= 4 && (x64_fold_load(F, in->b, j, size) || (in->op == tgOp_Add && x64_fold_load(F, in->a, j, size)))) {
			L->am.data[in->dst].ok = false; // a load is no term of an address
		}
		break;
	}
	case tgOp_Mul: {
		u32 x = in->a, y = in->b;
		if (L->is_const.data[x]) tg_swap(u32, x, y);
		if (L->is_const.data[x]) break;
		if (x64_is_const(L, y, &k) && (k == 3 || k == 5 || k == 9)) {
			x64Amode *am = &L->am.data[in->dst];
			am->b = am->x = x;
			am->s = (u8)(k - 1);
			am->ok = am->lea = true;
			break;
		}
		if (size < 4) break;
		if (!x64_fold_load(F, y, j, size)) x64_fold_load(F, x, j, size);
		break;
	}
	case tgOp_And:
	case tgOp_Or:
	case tgOp_Xor:
		if (size < 4 || L->is_const.data[in->a] || L->is_const.data[in->b]) break;
		if (!x64_fold_load(F, in->b, j, size)) x64_fold_load(F, in->a, j, size);
		break;
	case tgOp_FAdd:
	case tgOp_FMul:
		if (!x64_fold_load(F, in->b, j, size)) x64_fold_load(F, in->a, j, size);
		break;
	case tgOp_FSub:
	case tgOp_FDiv:
		x64_fold_load(F, in->b, j, size);
		break;
	case tgOp_ICmp:
		if (!x64_fold_load(F, in->b, j, size)) x64_fold_load(F, in->a, j, size);
		break;
	case tgOp_FCmp:
		// the operand the lowering compares with
		x64_fold_load(F, in->aux == tgCond_FLT || in->aux == tgCond_FLE ? in->a : in->b, j, size);
		break;
	case tgOp_Zext:
	case tgOp_Sext:
		x64_fold_load(F, in->a, j, tg_type_size((tgType)in->aux));
		break;
	}
}

typedef struct x64FoldDef { x64Fold *F; tgInstr const *in; i32 at; } x64FoldDef;

TG_INTERNAL void x64_fold_note_def(void *ctx, u32 v, bool is_def) {
	x64FoldDef *D = (x64FoldDef *)ctx;
	if (!is_def || v == 0) return;
	D->F->L->def.data[v] = D->in;
	D->F->at.data[v] = D->at;
}

// Decides what folds, each block front to back, so an instruction's operands are settled first.
TG_INTERNAL void x64_fold_proc(x64Lower *L) {
	tgProc *p = L->p;
	tg_array_make(tg_proc_arena(p), &L->fold, p->vregs.count);
	tg_array_make(tg_proc_arena(p), &L->def, p->vregs.count);
	tg_array_make(tg_proc_arena(p), &L->am, p->vregs.count);
	x64Fold F;
	memset(&F, 0, sizeof(F));
	F.L = L;
	tg_array_make(tg_proc_arena(p), &F.at, p->vregs.count);
	for (isize bi = 0; bi < p->order.count; bi++) {
		F.b = p->order.data[bi];
		for (isize j = 0; j < F.b->instrs.count; j++) {
			tgInstr const *in = &F.b->instrs.data[j];
			x64FoldDef D;
			D.F = &F;
			D.in = in;
			D.at = (i32)j;
			tg_for_each_vreg(p, in, x64_fold_note_def, &D);
			if (!x64_skipped(L, in)) x64_fold_instr(&F, in, j);
		}
	}
	tg_array_free(&F.at);
}

typedef struct x64Written { x64Lower *L; u32 gprs, floats; } x64Written;

TG_INTERNAL void x64_note_written(void *ctx, u32 v, bool is_def) {
	x64Written *w = (x64Written *)ctx;
	i8 r = is_def && v != 0 ? w->L->reg.data[v] : TG_NOREG;
	if (r >= TG_FREG)       w->floats |= 1u << (r - TG_FREG);
	else if (r != TG_NOREG) w->gprs |= 1u << r;
}

// The registers of the locals and of the results of the instructions that emit code.
TG_INTERNAL void x64_written_regs(x64Lower *L, u32 *gprs, u32 *floats) {
	tgProc *p = L->p;
	x64Written w;
	w.L = L;
	w.gprs = 0;
	w.floats = 0;
	for (isize i = 0; i < L->local_reg.count; i++) {
		i8 r = L->local_reg.data[i];
		if (r >= TG_FREG)       w.floats |= 1u << (r - TG_FREG);
		else if (r != TG_NOREG) w.gprs |= 1u << r;
	}
	for (isize bi = 0; bi < p->order.count; bi++) {
		tgBlock *b = p->order.data[bi];
		for (isize i = 0; i < b->instrs.count; i++) {
			tgInstr const *in = &b->instrs.data[i];
			if (!x64_skipped(L, in)) tg_for_each_vreg(p, in, x64_note_written, &w);
		}
	}
	*gprs = w.gprs;
	*floats = w.floats;
}

////////////////////////////////////////////////////////////////
// O2: the order of the blocks
////////////////////////////////////////////////////////////////

// Where each block's jumps end up: a block that only jumps on is skipped. Without debug info
// only, where such a block may hold a line.
TG_INTERNAL void x64_thread_jumps(x64Lower *L) {
	tgProc *p = L->p;
	tg_array_make(tg_proc_arena(p), &L->thread, p->blocks.count);
	for (isize i = 0; i < p->blocks.count; i++) L->thread.data[i] = (i32)i;
	if (tg_debug_info(p->m)) return;
	for (isize i = 0; i < p->order.count; i++) {
		tgBlock *b = p->order.data[i];
		for (isize k = 0; k < b->instrs.count; k++) {
			tgInstr const *in = &b->instrs.data[k];
			if (in->op == tgOp_Loc || in->op == tgOp_Scope || (in->op == tgOp_Nop && in->imm == 0) || x64_skipped(L, in)) continue;
			if (in->op == tgOp_Jump) L->thread.data[b->index] = (i32)in->imm;
			break;
		}
	}
	// follow the chains; one that is a cycle, an empty endless loop, stays as it is
	for (isize i = 0; i < p->order.count; i++) {
		i32 from = p->order.data[i]->index, to = from;
		for (i32 hops = 0; hops < 64 && L->thread.data[to] != to; hops++) to = L->thread.data[to];
		L->thread.data[from] = L->thread.data[to] == to ? to : from;
	}
}

// Like a64_chain_blocks: a block that only one jump reaches goes right after the block jumping
// to it. The blocks no jump reaches any more after x64_thread_jumps go.
TG_INTERNAL void x64_chain_blocks(x64Lower *L, tgBlockPtrArray *order) {
	tgProc *p = L->p;
	isize n = order->count;
	tgI32Array preds;
	tg_array_make(tg_proc_arena(p), &preds, p->blocks.count);
	tgBoolArray done;
	tg_array_make(tg_proc_arena(p), &done, p->blocks.count);
	for (isize i = 0; i < n; i++) {
		tgBlock *b = order->data[i];
		if (i > 0 && L->thread.data[b->index] != b->index) {
			done.data[b->index] = true;
			continue;
		}
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr const *in = &b->instrs.data[ii];
			if (in->op == tgOp_Jump) preds.data[L->thread.data[in->imm]]++;
			if (in->op == tgOp_Branch) { preds.data[L->thread.data[in->imm]]++; preds.data[L->thread.data[in->c]]++; }
		}
	}
	tgBlockPtrArray out;
	memset(&out, 0, sizeof(out));
	out.arena = tg_proc_arena(p);
	tg_array_reserve(&out, n);
	for (isize i = 0; i < n; i++) {
		tgBlock *b = order->data[i];
		if (done.data[b->index]) continue;
		for (;;) {
			done.data[b->index] = true;
			tg_array_add(&out, b);
			if (b->instrs.count == 0) break;
			tgInstr const *last = &b->instrs.data[b->instrs.count-1];
			if (last->op != tgOp_Jump) break;
			tgBlock *t = p->blocks.data[L->thread.data[last->imm]];
			if (!t->placed || done.data[t->index] || preds.data[t->index] != 1 || t->cold != b->cold) break;
			b = t;
		}
	}
	memcpy(order->data, out.data, (size_t)out.count * sizeof(order->data[0]));
	order->count = out.count;
	tg_array_free(&out);
	tg_array_free(&preds);
	tg_array_free(&done);
}

// What x64_lower_proc does at each block: whether a jump back to it repeats its code instead, as in
// a64_dup_heads, and whether it is aligned, being where a loop's next round starts. `pos` is
// each block's place in the order.
typedef struct x64Loops {
	tgBoolArray dup, align;
	tgI32Array  pos;
} x64Loops;

// Loops start on this many bytes, like procedures.
enum { X64_LOOP_ALIGN = 16 };
// The longest block repeated, with what emits no code: each jump back to it walks all of it.
enum { X64_LOOP_TEST_MAX = 32 };

// Whether a few instructions of b only compute and test a condition.
TG_INTERNAL bool x64_is_loop_test(x64Lower *L, tgBlock *b) {
	if (b->cold || b->instrs.count == 0 || b->instrs.count > X64_LOOP_TEST_MAX || b->instrs.data[b->instrs.count-1].op != tgOp_Branch) return false;
	i32 code = 0;
	for (isize k = 0; k + 1 < b->instrs.count; k++) {
		tgInstr const *in = &b->instrs.data[k];
		if (in->op == tgOp_Loc || in->op == tgOp_Scope) continue;
		if (in->op == tgOp_Nop) {
			if (in->imm == 2) return false; // the end of the prologue, which is one place
			continue;
		}
		if (in->op == tgOp_Load ? (in->flags & tgInstrFlag_Volatile) != 0 : !tg_op_is_pure(in->op)) return false;
		if (!x64_skipped(L, in) && ++code > 4) return false;
	}
	return true;
}

TG_INTERNAL void x64_find_loops(x64Lower *L, tgBlockPtrArray const *order, x64Loops *loops) {
	tgProc *p = L->p;
	tg_array_make(tg_proc_arena(p), &loops->dup, p->blocks.count);
	tg_array_make(tg_proc_arena(p), &loops->align, p->blocks.count);
	tg_array_make(tg_proc_arena(p), &loops->pos, p->blocks.count);
	i32 *pos = loops->pos.data;
	for (isize i = 0; i < order->count; i++) pos[order->data[i]->index] = (i32)i;
	for (isize i = 0; i < order->count; i++) {
		tgBlock *b = order->data[i];
		if (b->instrs.count == 0) continue;
		tgInstr const *last = &b->instrs.data[b->instrs.count-1];
		if (last->op == tgOp_Jump) {
			i32 h = x64_target(L, (i32)last->imm);
			if (pos[h] > i) continue;
			tgBlock *head = p->blocks.data[h];
			if (pos[h] == 0 || !x64_is_loop_test(L, head)) {
				loops->align.data[h] = true;
				continue;
			}
			loops->dup.data[h] = true;
			// the repeated test branches past the head, into the body
			last = &head->instrs.data[head->instrs.count-1];
		}
		if (last->op == tgOp_Branch) {
			i32 t = x64_target(L, (i32)last->imm), f = x64_target(L, (i32)last->c);
			if (pos[t] <= i) loops->align.data[t] = true;
			if (pos[f] <= i) loops->align.data[f] = true;
		}
	}
}

////////////////////////////////////////////////////////////////
// O2: leaf procedures without a frame
////////////////////////////////////////////////////////////////

// Whether p touches neither its frame nor the stack: it needs no rbp then, and the return address
// stays at rsp. Only plain ops count; anything that calls, pushes or uses the red zone keeps the frame.
TG_INTERNAL bool x64_can_skip_frame(x64Lower *L, bool sp_moves) {
	tgProc *p = L->p;
	if (tg_debug_info(p->m) || tg_is_win64(p->m) || p->naked || sp_moves) return false;
	if (L->frame_size != 0 || L->saved_count != 0 || p->call_align > 16) return false;
	for (isize i = 0; i < p->params_in.count; i++) {
		tgParamIn const *in = &p->params_in.data[i];
		if (in->loc == tgLoc_Stack || in->dst.kind != tgMem_Local || L->local_reg.data[in->dst.base] < 0) return false;
	}
	for (isize bi = 0; bi < p->order.count; bi++) {
		tgBlock *b = p->order.data[bi];
		for (isize i = 0; i < b->instrs.count; i++) {
			tgInstr const *in = &b->instrs.data[i];
			switch (in->op) {
			case tgOp_Nop:
			case tgOp_Loc:
			case tgOp_Scope:
			case tgOp_Load:
			case tgOp_Store:
			case tgOp_SDiv:
			case tgOp_UDiv:
			case tgOp_SRem:
			case tgOp_URem:
			case tgOp_Jump:
			case tgOp_Branch:
			case tgOp_Unreachable:
			case tgOp_Trap:
				break;
			case tgOp_Ret: {
				tgCall const *c = &p->calls.data[(isize)in->imm];
				for (isize k = 0; k < c->args.count; k++) {
					if (c->args.data[k].kind != tgCallArg_Gpr && c->args.data[k].kind != tgCallArg_Xmm) return false;
				}
				break;
			}
			default:
				if (!tg_op_is_pure(in->op)) return false;
				break;
			}
			if (in->op != tgOp_Load && in->op != tgOp_Store && in->op != tgOp_Lea) continue;
			if (in->mem.kind == tgMem_Incoming) return false;
			if (in->mem.kind == tgMem_Local && L->local_reg.data[in->mem.base] < 0) return false;
		}
	}
	return true;
}

////////////////////////////////////////////////////////////////
// Procedures
////////////////////////////////////////////////////////////////

// Notes that the code from here on belongs to `scope`.
TG_INTERNAL void x64_scope_mark(x64Lower *L, tgProcDebug *dbg, i32 scope, bool cold) {
	tgScopeMark mark;
	mark.code_offset = (i32)(tg_pos(&L->a) - L->proc_start);
	mark.scope = scope;
	mark.cold = cold;
	tg_array_add(&dbg->scope_marks, mark);
}

// Lowers instruction i of block b, whose code falls through to next_block.
TG_INTERNAL void x64_lower_at(x64Lower *L, tgBlock *b, isize i, i32 next_block) {
	tgInstr const *in = &b->instrs.data[i];
	if (x64_skipped(L, in)) return;
	if (in->op == tgOp_Loc || in->op == tgOp_Nop) {
		x64_lower_instr(L, in);
		return;
	}
	L->next_block = i+1 == b->instrs.count ? next_block : -1;
	L->fuse = false;
	if (in->op == tgOp_ICmp || in->op == tgOp_FCmp || tg_op_is_ovf(in->op)) {
		isize j = x64_next_code(L, b, i);
		L->fuse = j >= 0 && x64_can_fuse(L, in, &b->instrs.data[j]);
	}
	u32 flags = L->flags_vreg;
	// only the instruction right after a store sees it
	L->stored.valid = L->stored.fresh;
	L->stored.fresh = false;
	x64_lower_instr(L, in);
	TG_ASSERT_MSG(flags == 0 || L->flags_vreg != flags, "tg: an op did not read the flags");
}

TG_INTERNAL void x64_lower_proc(tgProc *p, tgLowerOut *out) {
	tgModule *m = p->m;
	x64Lower L;
	memset(&L, 0, sizeof(L));
	L.p = p;
	L.out = out;
	L.o2 = tg_opt_o2(m);
	L.a.m = m;
	L.a.code = &out->text;
	L.a.relocs = &out->relocs;
	tg_array_make_cap(tg_proc_arena(p), &L.fixups, 0, 64);

	x64_lower_layout(&L);
	if (p->fail_reason != NULL) return;

	tgAsm *a = &L.a;
	// 16 byte aligned procedure starts
	out->align = 16;
	L.proc_start = tg_pos(a);

	// the arrays of dbg live as long as the module, in its arena
	tgProcDebug dbg;
	tg_proc_debug_init(&dbg, &p->m->arena);
	dbg.name = p->debug_name.len > 0 ? p->debug_name : p->name;
	dbg.link_name = p->name;
	dbg.sym = p->sym;
	dbg.start = L.proc_start;
	dbg.file_id = p->decl_file;
	dbg.line = p->decl_line;
	dbg.line_entry_start = (i32)out->lines.count;
	dbg.type = p->debug_type;
	dbg.naked = p->naked;

	// prologue
	L.incoming_base = 16;
	tg_array_reserve(&dbg.saved_regs, L.saved_count);
	tg_array_reserve(&dbg.scope_marks, 16);
	if (p->naked) {
		TG_ASSERT(L.saved_count == 0 && p->locals.count == 0 && p->params_in.count == 0);
	} else if (tg_is_win64(p->m)) {
		x64_win64_prologue(&L, &dbg);
	} else if (L.no_frame) {
		dbg.naked = true; // for the unwinder: the cfa stays rsp+8
	} else {
		x64_push(a, RBP);
		x64_mov_rm_r(a, 8, x64_r(RBP), RSP);
		if (L.frame_size > 0) {
			x64_enc(a, X64_W, 0x81, 5, x64_r(RSP), 4); // sub rsp, imm32
			tg_u32(a, (u32)L.frame_size);
		}
		if (p->call_align > 16) {
			// stack arguments aligned past 16 bytes: the outgoing area at rsp is aligned for
			// them, the frame below rbp stays where it is
			x64_alu_rm_imm(a, ALU_AND, 8, x64_r(RSP), -p->call_align);
		}
		for (i32 i = 0; i < L.saved_count; i++) {
			u8 r = L.saved[i];
			x64_mov_rm_r(a, 8, x64_m(RBP, L.save_offset[i]), r);
			tgSavedReg s;
			s.dwarf_reg = x64_dwarf_reg(r);
			s.frame_offset = L.save_offset[i];
			tg_array_add(&dbg.saved_regs, s);
		}
	}
	dbg.saved_at = (i32)(tg_pos(a) - L.proc_start);
	for (isize i = 0; i < p->locals.count; i++) {
		tgLocal const *l = &p->locals.data[i];
		if (l->over_align <= 16) continue;
		// lea r11, [rbp + raw + align-1]; and r11, -align; mov [rbp + slot], r11
		x64_lea(a, R11, x64_m(RBP, l->raw_offset + (i32)l->over_align - 1));
		x64_alu_rm_imm(a, ALU_AND, 8, x64_r(R11), -(i32)l->over_align);
		x64_mov_rm_r(a, 8, x64_m(RBP, l->frame_offset), R11);
	}
	for (isize i = 0; i < p->params_in.count; i++) {
		tgParamIn const *in = &p->params_in.data[i];
		if (in->dst.kind == tgMem_Local && L.local_reg.data[in->dst.base] >= 0) continue;
		x64Opnd dst = x64_mem_opnd(&L, in->dst, R11);
		switch (in->loc) {
		case tgLoc_Gpr:
			x64_store_bytes_gpr(&L, dst, in->reg, in->size);
			break;
		case tgLoc_Xmm:
			x64_store_xmm(&L, dst, in->reg, in->size);
			break;
		case tgLoc_Stack:
			if (in->type == tgType_V128) {
				u8 scratch_xmm = tg_is_win64(p->m) ? 4 : 15; // xmm4 is volatile on Win64; xmm15 is callee-saved there
				x64_movups_x_m(a, scratch_xmm, x64_m(RBP, L.incoming_base + in->stack_offset));
				x64_movups_m_x(a, dst, scratch_xmm);
			} else {
				x64_mov_r_rm(a, 8, RAX, x64_m(RBP, L.incoming_base + in->stack_offset));
				x64_store_bytes_gpr(&L, dst, RAX, in->size);
			}
			break;
		}
	}
	// the promoted ones stay in the register they arrive in or move to a callee saved one
	for (isize i = 0; i < p->params_in.count; i++) {
		tgParamIn const *in = &p->params_in.data[i];
		if (in->dst.kind != tgMem_Local || L.local_reg.data[in->dst.base] < 0) continue;
		i8 lr = L.local_reg.data[in->dst.base];
		x64Opnd src = x64_m(RBP, L.incoming_base + in->stack_offset);
		if (lr >= TG_FREG) {
			u8 x = (u8)(lr - TG_FREG);
			if (in->loc == tgLoc_Xmm) {
				x64_movaps(a, x, in->reg);
			} else {
				TG_ASSERT(in->loc == tgLoc_Stack);
				x64_movs_x_rm(a, in->size, x, src);
			}
		} else if (in->loc == tgLoc_Gpr) {
			x64_extend(a, tgExt_Zero, in->size, (u8)lr, in->reg);
		} else {
			TG_ASSERT(in->loc == tgLoc_Stack);
			x64_load_ext(a, in->size, false, (u8)lr, src);
		}
	}
	// like LLVM's prologue_end: a breakpoint on the procedure stops here, its parameters in place. That is
	// after the prologue's moves, or with tyg_debug_param after the front end's stores, at its marker.
	bool prologue_mark = tg_debug_info(p->m) && dbg.line > 0 && !p->naked;
	if (prologue_mark && p->params_ready == 0) {
		dbg.prologue_end = (i32)(tg_pos(a) - L.proc_start);
		tg_b(a, 0x90);
	}

	// cold blocks go last, so the hot path falls through
	tgBlockPtrArray order;
	memset(&order, 0, sizeof(order));
	order.arena = tg_proc_arena(p);
	tg_array_reserve(&order, p->order.count);
	for (isize i = 0; i < p->order.count; i++) if (!p->order.data[i]->cold) tg_array_add(&order, p->order.data[i]);
	for (isize i = 0; i < p->order.count; i++) if (p->order.data[i]->cold)  tg_array_add(&order, p->order.data[i]);

	x64Loops loops;
	memset(&loops, 0, sizeof(loops));
	if (L.o2) {
		x64_thread_jumps(&L);
		x64_chain_blocks(&L, &order);
		x64_find_loops(&L, &order, &loops);
	}

	for (isize bi = 0; bi < order.count; bi++) {
		tgBlock *b = order.data[bi];
		i32 next_block = bi+1 < order.count ? order.data[bi+1]->index : -1;
		if (L.o2 && loops.align.data[b->index] && !b->cold) x64_nops(a, (L.proc_start - tg_pos(a)) & (X64_LOOP_ALIGN-1));
		b->code_offset = (i32)tg_pos(a);
		x64_scope_mark(&L, &dbg, b->debug_scope, b->cold);
		for (isize i = 0; i < b->instrs.count; i++) {
			tgInstr const *in = &b->instrs.data[i];
			if (in->op == tgOp_Scope) {
				x64_scope_mark(&L, &dbg, (i32)in->imm, b->cold);
				continue;
			}
			if (in->op == tgOp_Jump && i+1 == b->instrs.count) {
				i32 to = x64_target(&L, (i32)in->imm);
				// a jump to the next block is a fallthrough, but like LLVM's a block with no other code keeps it for
				// its line, except the first, which LLVM fills with the parameters' stores
				if (to == next_block && !(tg_debug_info(p->m) && bi > 0 && tg_pos(a) == b->code_offset)) continue;
				if (L.o2 && loops.dup.data[to] && loops.pos.data[to] <= bi) {
					// the loop's test again, instead of the jump back to it
					tgBlock *h = p->blocks.data[to];
					memset(&L.stored, 0, sizeof(L.stored));
					x64_scope_mark(&L, &dbg, h->debug_scope, b->cold);
					for (isize k = 0; k < h->instrs.count; k++) {
						tgInstr const *hin = &h->instrs.data[k];
						if (hin->op == tgOp_Scope) x64_scope_mark(&L, &dbg, (i32)hin->imm, b->cold);
						else x64_lower_at(&L, h, k, next_block);
					}
					continue;
				}
			}
			if (in->op == tgOp_Nop && in->imm == 2) {
				if (prologue_mark) {
					dbg.prologue_end = (i32)(tg_pos(a) - L.proc_start);
					tg_b(a, 0x90);
				}
				continue;
			}
			x64_lower_at(&L, b, i, next_block);
		}
		memset(&L.stored, 0, sizeof(L.stored));
		TG_ASSERT(L.flags_vreg == 0);
	}
	for (isize i = 0; i < L.fixups.count; i++) {
		x64Fixup const *f = &L.fixups.data[i];
		tgBlock *target = p->blocks.data[f->block];
		TG_ASSERT_MSG(target->placed, "jump to an unplaced block");
		x64_patch_rel32(a, f->at, target->code_offset);
	}

	dbg.end = tg_pos(a);
	dbg.line_entry_count = (i32)(out->lines.count - dbg.line_entry_start);

	// debug variables, now that frame offsets are known
	tg_array_reserve(&dbg.vars, p->debug_vars.count);
	tg_array_reserve(&dbg.scope_parent, p->debug_scope_parent.count);
	tg_array_add_elems(&dbg.scope_parent, p->debug_scope_parent.data, p->debug_scope_parent.count);
	tg_array_reserve(&dbg.inline_sites, p->inline_sites.count);
	tg_array_add_elems(&dbg.inline_sites, p->inline_sites.data, p->inline_sites.count);
	for (isize i = 0; i < p->debug_vars.count; i++) {
		tgDebugVar v = p->debug_vars.data[i];
		if (v.local >= 0) {
			tgLocal const *l = &p->locals.data[v.local];
			if (l->over_align > 16) {
				// the slot holds the variable's address
				if (v.by_ref || v.frame_offset_fixup != 0) continue;
				v.by_ref = true;
			}
			v.frame_offset_fixup += l->frame_offset;
			if (L.local_reg.data[v.local] >= 0) {
				v.in_reg = true;
				i8 lr = L.local_reg.data[v.local];
				v.dwarf_reg = lr >= TG_FREG ? (u8)(17 + lr - TG_FREG) : x64_dwarf_reg((u8)lr); // xmm0 is 17
			}
		}
		tg_array_add(&dbg.vars, v);
	}
	out->dbg = dbg;

	tg_array_free(&order);
	tg_array_free(&loops.dup);
	tg_array_free(&loops.align);
	tg_array_free(&loops.pos);
	tg_array_free(&L.fold);
	tg_array_free(&L.def);
	tg_array_free(&L.am);
	tg_array_free(&L.thread);
	tg_array_free(&L.fixups);
	tg_array_free(&L.slot);
	tg_array_free(&L.uses);
	tg_array_free(&L.reg);
	tg_array_free(&L.is_const);
	tg_array_free(&L.cval);
	tg_array_free(&L.in_block);
	tg_array_free(&L.local_reg);
	tg_array_free(&L.remat);
	tg_array_free(&L.rmem);
	tg_array_free(&L.zx);
}
