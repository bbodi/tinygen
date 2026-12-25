// TYG_OPT_O3. tyg_proc_end only checks and packs a procedure (tg_o3_queue), and tyg_module_emit
// lowers all of them in definition order (tg_o3_flush). By then every body is known, so a call can
// be replaced by its callee's body, whichever is defined first. Small counted loops are unrolled.
//
// The inliner copies the builder's IR, before any pass, since the passes do not keep tgO3Call up to
// date. It binds the arguments to the locals that receive the parameters, by the values and types of
// the call and not by registers, so it works the same for each calling convention. Every vreg of a
// copy is new, which keeps one definition per vreg; the locals carry values between copies.

enum {
	TG_O3_CALLEE_COST    = 80,   // the largest body copied into a caller, in instructions
	TG_O3_CALLEE_BLOCKS  = 16,
	TG_O3_PEEL_COST      = 40,   // and the largest one that calls itself
	TG_O3_PEEL_BLOCKS    = 8,
	TG_O3_PEEL_LEVELS    = 2,
	TG_O3_PEEL_TOTAL     = 300,  // what the levels of one call may add
	TG_O3_CALLER_COST    = 2500, // a caller grows no further
	TG_O3_CALLER_LOCALS  = 64 << 10, // the bytes of locals it may gain
	TG_O3_LOOP_COST      = 28,   // the largest loop body unrolled, twice
	TG_O3_LOOP_COST_4    = 16,   // four times
};

// Whether the instruction makes code. A constant is mostly an operand of another one.
TG_INTERNAL bool tg__o3_counts(tgOp op) {
	return op != tgOp_Nop && op != tgOp_Loc && op != tgOp_Scope && op != tgOp_IConst;
}

TG_INTERNAL bool tg__o3_has_call(tgOp op) { return op == tgOp_Call || op == tgOp_Ret || op == tgOp_Syscall; }

////////////////////////////////////////////////////////////////
// Packing
////////////////////////////////////////////////////////////////

// A copy of an array's items in arena `ar`. Both arrays have the same type.
#define TG__O3_COPY(ar, dst, src) do { \
	isize tg__k = (src)->count; \
	memset((dst), 0, sizeof(*(dst))); \
	(dst)->arena = (ar); \
	if (tg__k > 0) { \
		*(void **)&(dst)->data = tg_arena_alloc_raw((ar), (isize)sizeof(*(src)->data) * tg__k, 16); \
		memcpy((dst)->data, (src)->data, sizeof(*(src)->data) * (usize)tg__k); \
		(dst)->count = (dst)->cap = tg__k; \
	} \
} while (0)

TG_INTERNAL void *tg__o3_dup(tgArena *a, void const *data, isize size) {
	if (size <= 0) return NULL;
	return memcpy(tg_arena_alloc_raw(a, size, 16), data, (usize)size);
}

TG_INTERNAL tgCall tg__o3_copy_call(tgArena *a, tgCall const *c) {
	tgCall r = *c;
	r.args.data = (tgCallArg *)tg__o3_dup(a, c->args.data, c->args.count * (isize)sizeof(tgCallArg));
	r.rets.data = (tgCallRet *)tg__o3_dup(a, c->rets.data, c->rets.count * (isize)sizeof(tgCallRet));
	if (c->o3 != NULL) {
		r.o3 = (tgO3Call *)tg__o3_dup(a, c->o3, sizeof(tgO3Call));
		r.o3->args = (tgArgValue *)tg__o3_dup(a, c->o3->args, c->o3->count * (isize)sizeof(tgArgValue));
	}
	return r;
}

// What p and q share: everything but the blocks, the calls and the vregs' infos.
TG_INTERNAL void tg__o3_copy_proc(tgArena *a, tgProc *q, tgProc const *p) {
	*q = *p;
	q->curr = NULL;
	memset(&q->blocks, 0, sizeof(q->blocks));
	memset(&q->order, 0, sizeof(q->order));
	memset(&q->structs, 0, sizeof(q->structs));
	memset(&q->s_open, 0, sizeof(q->s_open));
	memset(&q->sw_bodies, 0, sizeof(q->sw_bodies));
	memset(&q->c_va_types, 0, sizeof(q->c_va_types));
	memset(&q->calls, 0, sizeof(q->calls));
	memset(&q->vinfo, 0, sizeof(q->vinfo));
	q->blocks.arena = q->order.arena = q->structs.arena = q->s_open.arena = a;
	q->sw_bodies.arena = q->c_va_types.arena = q->calls.arena = q->vinfo.arena = a;
	TG__O3_COPY(a, &q->vregs, &p->vregs);
	TG__O3_COPY(a, &q->locals, &p->locals);
	TG__O3_COPY(a, &q->switches, &p->switches);
	TG__O3_COPY(a, &q->sw_values, &p->sw_values);
	TG__O3_COPY(a, &q->sw_targets, &p->sw_targets);
	TG__O3_COPY(a, &q->params_in, &p->params_in);
	TG__O3_COPY(a, &q->param_vals, &p->param_vals);
	TG__O3_COPY(a, &q->param_locals, &p->param_locals);
	TG__O3_COPY(a, &q->debug_vars, &p->debug_vars);
	TG__O3_COPY(a, &q->debug_scope_parent, &p->debug_scope_parent);
	TG__O3_COPY(a, &q->inline_sites, &p->inline_sites);
	if (p->debug_name.len > 0) q->debug_name = tg_str_dup_arena(a, p->debug_name);
	for (isize i = 0; i < q->debug_vars.count; i++) q->debug_vars.data[i].name = tg_str_dup_arena(a, q->debug_vars.data[i].name);
	for (isize i = 0; i < q->inline_sites.count; i++) q->inline_sites.data[i].name = tg_str_dup_arena(a, q->inline_sites.data[i].name);
}

TG_INTERNAL bool tg__o3_info_matters(tgVregInfo const *i) {
	return !i->is_k && (i->umax != ~0ull || i->kbase != 0 || i->suma != 0);
}

// The i-th parameter whose pointer the local l receives, or -1. The hidden result's is
// the count of the parameters.
TG_INTERNAL i32 tg__o3_pointer_param(tgProc const *p, u32 l) {
	if ((i32)l == p->sret_local) return p->sig->count;
	for (isize i = 0; i < p->param_locals.count; i++) {
		if (p->param_locals.data[i] == (i32)l && p->abi->params.data[i].kind == tgArg_Indirect) return (i32)i;
	}
	return -1;
}

// The by-value parameter that the incoming memory at `offset` belongs to, or -1.
TG_INTERNAL i32 tg__o3_incoming_param(tgProc const *p, i64 offset) {
	for (isize i = 0; i < p->abi->params.count; i++) {
		tgAbiArg const *arg = &p->abi->params.data[i];
		if (arg->kind == tgArg_ByVal && offset >= arg->stack_offset && offset < arg->stack_offset + arg->type->size) return (i32)i;
	}
	return -1;
}

// Whether the body can go into a caller: it needs no frame, arguments or stack of its own.
TG_INTERNAL bool tg__o3_instr_moves(tgProc const *p, tgInstr const *in) {
	switch (in->op) {
	case tgOp_Alloca:
	case tgOp_StackPointer:
	case tgOp_StackRestore:
	case tgOp_ReturnAddress:
	case tgOp_FrameAddress:
	case tgOp_X87:
	case tgOp_Syscall:
	case tgOp_VaStart:
	case tgOp_VaArg:
	case tgOp_VaCopy:
		return false;
	case tgOp_Call:
	case tgOp_Ret: {
		tgCall const *c = &p->calls.data[(isize)in->imm];
		if (c->returns_twice || c->o3 == NULL) return false;
		for (isize i = 0; i < c->args.count; i++) {
			tgMem const *m = &c->args.data[i].mem;
			if (m->kind == tgMem_Incoming || (m->kind == tgMem_Local && tg__o3_pointer_param(p, m->base) >= 0)) return false;
		}
		return true;
	}
	}
	if (in->mem.kind == tgMem_Incoming) return in->op == tgOp_Lea && tg__o3_incoming_param(p, in->mem.offset) >= 0;
	if (in->mem.kind == tgMem_Local && tg__o3_pointer_param(p, in->mem.base) >= 0) {
		return in->op == tgOp_Load && in->type == tgType_I64 && in->mem.offset == 0 && !(in->flags & tgInstrFlag_Volatile);
	}
	return true;
}

TG_INTERNAL i64 tg__o3_local_bytes(tgProc const *p) {
	i64 n = 0;
	for (isize i = 0; i < p->locals.count && n <= TG_MAX_FRAME; i++) n += p->locals.data[i].size + p->locals.data[i].over_align + 16;
	return n;
}

// Packs p into q, which goes to the module's o3_arena.
TG_INTERNAL void tg__o3_pack(tgProc *p, tgO3Proc *q) {
	tgArena *a = &p->m->o3_arena;
	memset(q, 0, sizeof(*q));
	tg__o3_copy_proc(a, &q->p, p);
	q->block_count = (i32)p->blocks.count;

	isize instrs = 0, calls = 0, direct = 0, infos = 0;
	for (isize bi = 0; bi < p->order.count; bi++) {
		tgInstrArray const *is = &p->order.data[bi]->instrs;
		for (isize ii = 0; ii < is->count; ii++) {
			tgInstr const *in = &is->data[ii];
			instrs += in->op != tgOp_Nop || in->imm != 0;
			calls += tg__o3_has_call(in->op);
			direct += in->op == tgOp_Call;
		}
	}
	for (isize v = 0; v < p->vinfo.count; v++) infos += tg__o3_info_matters(&p->vinfo.data[v]);
	q->infos = tg_alloc_items(a, tgO3Info, infos);
	for (isize v = 0; v < p->vinfo.count; v++) {
		if (!tg__o3_info_matters(&p->vinfo.data[v])) continue;
		q->infos[q->info_count].v = (u32)v;
		q->infos[q->info_count++].info = p->vinfo.data[v];
	}

	bool variadic = (p->sig->flags & TYG_SIG_VARIADIC) != 0;
	q->can_inline = !variadic && !p->naked && p->order.count <= TG_O3_CALLEE_BLOCKS;
	q->takes_calls = !p->naked;
	for (isize i = 0; i < p->param_locals.count; i++) q->can_inline = q->can_inline && p->param_locals.data[i] >= 0;
	q->local_bytes = tg__o3_local_bytes(p);
	tgInstr *to = (tgInstr *)tg_arena_alloc_raw(a, instrs * (isize)sizeof(tgInstr), 16);
	tgBlock *blocks = tg_alloc_items(a, tgBlock, p->order.count);
	tg_array_reserve(&q->p.blocks, p->order.count);
	tg_array_reserve(&q->p.calls, calls);
	q->callees.data = tg_alloc_items(a, i32, direct);
	for (isize bi = 0; bi < p->order.count; bi++) {
		tgBlock const *b = p->order.data[bi];
		tgBlock *c = &blocks[bi];
		*c = *b;
		memset(&c->instrs, 0, sizeof(c->instrs));
		c->instrs.arena = a;
		c->instrs.data = to;
		tg_array_add(&q->p.blocks, c);
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr in = b->instrs.data[ii];
			if (in.op == tgOp_Nop && in.imm == 0) continue;
			q->cost += tg__o3_counts(in.op);
			q->can_inline = q->can_inline && tg__o3_instr_moves(p, &in);
			if (tg__o3_has_call(in.op)) {
				tgCall const *call = &p->calls.data[(isize)in.imm];
				if (call->returns_twice) q->takes_calls = false;
				if (in.op == tgOp_Call && call->target_sym >= 0) {
					q->callees.data[q->callees.count++] = call->target_sym;
					q->recursive = q->recursive || call->target_sym == p->sym;
				}
				in.imm = q->p.calls.count;
				tg_array_add(&q->p.calls, tg__o3_copy_call(a, call));
			}
			*to++ = in;
			c->instrs.count++;
		}
		c->instrs.cap = c->instrs.count;
	}
}

// The blocks and calls of the packed q added to p, their ids counted from the ends of p's arrays.
// Returns the first new block's id.
TG_INTERNAL i32 tg__o3_add_blocks(tgProc *p, tgO3Proc const *q) {
	tgArena *a = tg_proc_arena(p);
	i32 first = (i32)p->blocks.count;
	i32 first_call = (i32)p->calls.count;
	tgBlock *blocks = tg_alloc_items(a, tgBlock, q->block_count);
	tg_array_reserve(&p->blocks, p->blocks.count + q->block_count);
	for (i32 i = 0; i < q->block_count; i++) {
		blocks[i].index = first + i;
		blocks[i].instrs.arena = a;
		tg_array_add(&p->blocks, &blocks[i]);
	}
	tg_array_reserve(&p->calls, p->calls.count + q->p.calls.count);
	for (isize i = 0; i < q->p.calls.count; i++) tg_array_add(&p->calls, tg__o3_copy_call(a, &q->p.calls.data[i]));
	for (isize bi = 0; bi < q->p.blocks.count; bi++) {
		tgBlock const *from = q->p.blocks.data[bi];
		tgBlock *b = p->blocks.data[first + from->index];
		*b = *from;
		b->index = first + from->index;
		TG__O3_COPY(a, &b->instrs, &from->instrs);
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr *in = &b->instrs.data[ii];
			if (tg__o3_has_call(in->op)) in->imm += first_call;
			else if (in->op == tgOp_Jump || in->op == tgOp_Branch) in->imm += first;
			if (in->op == tgOp_Branch) in->c += (u32)first;
		}
	}
	return first;
}

// What the builder knew of q's vregs, which are p's from `base` on.
TG_INTERNAL void tg__o3_add_infos(tgProc *p, tgO3Proc const *q, u32 base) {
	tgVregInfo none = {0, ~0ull, false, false, 0, 0, 0, 0};
	p->vinfo.count = tg_min(p->vinfo.count, (isize)base);
	tg_array_reserve(&p->vinfo, p->vregs.count);
	while (p->vinfo.count < p->vregs.count) tg_array_add(&p->vinfo, none);
	for (i32 i = 0; i < q->info_count; i++) {
		tgVregInfo *to = &p->vinfo.data[base + q->infos[i].v];
		*to = q->infos[i].info;
		if (to->kbase != 0) to->kbase += base;
		if (to->suma != 0) to->suma += base;
		if (to->sumb != 0) to->sumb += base;
	}
	for (isize bi = 0; bi < q->p.blocks.count; bi++) {
		tgInstrArray const *is = &q->p.blocks.data[bi]->instrs;
		for (isize ii = 0; ii < is->count; ii++) {
			tgInstr const *in = &is->data[ii];
			if (in->op != tgOp_IConst || !tg_type_is_int(in->type)) continue;
			p->vinfo.data[base + in->dst].is_k = true;
			p->vinfo.data[base + in->dst].k = tg_fold_norm(in->type, in->imm);
		}
	}
}

// The packed q as a procedure in the module's proc_arena, which holds nothing else.
TG_INTERNAL tgProc *tg__o3_unpack(tgModule *m, tgO3Proc const *q) {
	tg_arena_reset(&m->proc_arena);
	tgProc *p = tg_alloc_item(&m->proc_arena, tgProc);
	tg__o3_copy_proc(&m->proc_arena, p, &q->p);
	tg__o3_add_blocks(p, q);
	for (isize i = 0; i < q->p.blocks.count; i++) tg_array_add(&p->order, p->blocks.data[q->p.blocks.data[i]->index]);
	tg__o3_add_infos(p, q, 0);
	return p;
}

////////////////////////////////////////////////////////////////
// Queueing
////////////////////////////////////////////////////////////////

// No less than the frame the lowerings lay out, which they refuse past TG_MAX_FRAME: the locals, a
// slot for each vreg, the outgoing arguments and the saved registers.
TG_INTERNAL i64 tg__o3_frame_bound(tgProc const *p) {
	i64 low = 0, args = 0;
	for (isize i = 0; i < p->locals.count; i++) {
		tgLocal const *l = &p->locals.data[i];
		if (l->size > TG_MAX_FRAME || l->over_align > TG_MAX_FRAME || low > TG_MAX_FRAME) return TG_MAX_FRAME + 1;
		low += l->over_align > 16 ? tg_round_up(l->size + l->over_align, 16) + 16 : tg_round_up(l->size, l->align) + l->align;
	}
	for (isize i = 0; i < p->calls.count; i++) args = tg_max(args, (i64)p->calls.data[i].stack_size);
	return low + 8*p->vregs.count + tg_round_up(args, tg_max(16, p->call_align)) + 512;
}

// Packs the finished p for tg_o3_flush. had_func: its symbol was a function's before p defined it.
// False when its frame is too large, with p->fail_reason set.
TG_INTERNAL bool tg_o3_queue(tgProc *p, bool had_func) {
	tgModule *m = p->m;
	if (tg__o3_frame_bound(p) > TG_MAX_FRAME) {
		tg_fail(p, "stack frame too large");
		return false;
	}
	tgO3Proc q;
	TG_STAGE(m, "tinygen: o3 pack");
	tg__o3_pack(p, &q);
	q.had_func = had_func;
	tg_array_add(&m->o3_procs, q);
	TG_STAGE_END(m);
	return true;
}

////////////////////////////////////////////////////////////////
// Inlining
////////////////////////////////////////////////////////////////

typedef struct tgO3Inline {
	tgProc *         p;       // the caller
	tgO3Proc *       self;
	i32 const *      by_sym;  // symbol -> 1 + its place in o3_procs
	tgBlockPtrArray  order;   // the caller's new order
	i32              cost;
	i64              added_locals;
	bool             changed;
} tgO3Inline;

TG_INTERNAL void tg__o3_shift_vreg(void *ctx, u32 *slot, bool is_def) {
	(void)is_def;
	if (*slot != 0) *slot += *(u32 *)ctx;
}

TG_INTERNAL void tg__o3_shift_mem(tgMem *m, u32 vreg, u32 local) {
	if (m->kind == tgMem_Reg) m->base += vreg;
	else if (m->kind == tgMem_Local) m->base += local;
}

// Whether another object's definition can take the symbol's place.
TG_INTERNAL bool tg__o3_can_replace(tgModule *m, tgSymbol const *s) {
	if (s->flags & tgSymbolFlag_Weak) return true;
	return (s->flags & tgSymbolFlag_Global) && !(s->flags & (tgSymbolFlag_Hidden | tgSymbolFlag_Protected)) && tg_is_pic(m);
}

// Whether both types are passed and stored alike.
TG_INTERNAL bool tg__o3_same_shape(tyg_type const *x, tyg_type const *y) {
	bool vx = x == NULL || x->kind == tgT_Void, vy = y == NULL || y->kind == tgT_Void;
	if (vx || vy) return vx && vy;
	return x->size == y->size && tg_t_scalar(x) == tg_t_scalar(y);
}

// Whether the call passes what q takes. A cast can call it with another signature.
TG_INTERNAL bool tg__o3_fits(tgO3Call const *c, tgO3Proc const *q) {
	tyg_sig const *sig = q->p.sig;
	tgAbiFunc const *x = c->abi, *y = q->p.abi;
	if (x == NULL || x->c_vararg || c->count != sig->count || x->params.count != y->params.count) return false;
	if (x->has_sret != y->has_sret || x->ret.kind != y->ret.kind || !tg__o3_same_shape(c->ret, sig->ret)) return false;
	for (i32 i = 0; i < c->count; i++) {
		if (!tg__o3_same_shape(c->args[i].type, sig->params[i]) || x->params.data[i].kind != y->params.data[i].kind) return false;
		if ((c->args[i].val != 0) != (tg_t_scalar(sig->params[i]) != tgType_None)) return false;
	}
	return true;
}

// The procedure whose body replaces the call at `at` in b, or NULL. Inside the body of `peeled`,
// only its calls to itself are looked at.
TG_INTERNAL tgO3Proc *tg__o3_callee(tgO3Inline *I, tgBlock const *b, isize at, tgO3Proc const *peeled, i32 level, i32 peel_cost) {
	tgProc *p = I->p;
	tgModule *m = p->m;
	tgCall const *c = &p->calls.data[(isize)b->instrs.data[at].imm];
	if (c->target_sym < 0 || c->o3 == NULL || c->returns_twice || I->by_sym[c->target_sym] == 0) return NULL;
	tgO3Proc *q = &m->o3_procs.data[I->by_sym[c->target_sym] - 1];
	if (q == I->self || !q->can_inline || q->p.code_section != p->code_section) return NULL;
	if (tg__o3_can_replace(m, &m->symbols.data[c->target_sym])) return NULL;
	if (b->instrs.data[at+1].op == tgOp_Unreachable) return NULL; // a call that does not return is cold
	if (q->recursive) {
		if (I->self->recursive || q->cost > TG_O3_PEEL_COST || q->p.blocks.count > TG_O3_PEEL_BLOCKS) return NULL;
		if (level >= TG_O3_PEEL_LEVELS || peel_cost + q->cost > TG_O3_PEEL_TOTAL) return NULL;
	} else if (q->state != 2 || q->cost > TG_O3_CALLEE_COST) {
		return NULL;
	}
	if (peeled != NULL && q != peeled) return NULL;
	if (I->cost + q->cost > TG_O3_CALLER_COST || I->added_locals + q->local_bytes > TG_O3_CALLER_LOCALS) return NULL;
	return tg__o3_fits(c->o3, q) ? q : NULL;
}

// The scope and the line in force at instruction `at` of b.
TG_INTERNAL i32 tg__o3_place(tgBlock const *b, isize at, tgInstr *loc) {
	i32 scope = b->debug_scope;
	bool scoped = false;
	*loc = tg_instr(tgOp_Nop);
	for (isize i = at-1; i >= 0 && (!scoped || loc->op == tgOp_Nop); i--) {
		tgInstr const *in = &b->instrs.data[i];
		if (in->op == tgOp_Scope && !scoped) {
			scope = (i32)in->imm;
			scoped = true;
		}
		if (in->op == tgOp_Loc && loc->op == tgOp_Nop) *loc = *in;
	}
	return scope;
}

// The callee's scopes, variables and inlined bodies, below the caller's scope `parent`. Returns what
// to add to a scope of the callee.
TG_INTERNAL i32 tg__o3_add_debug(tgProc *p, tgO3Proc const *q, tgO3Call const *c, u32 local, i32 parent, tgInstr const *loc) {
	tgProc const *f = &q->p;
	i32 base = (i32)p->debug_scope_parent.count;
	for (isize i = 0; i < f->debug_scope_parent.count; i++) {
		i32 up = f->debug_scope_parent.data[i];
		tg_array_add(&p->debug_scope_parent, up < 0 ? parent : up + base);
	}
	if (!tg_debug_info(p->m)) return base;
	tgInlineSite site;
	memset(&site, 0, sizeof(site));
	site.scope = base;
	site.name = f->debug_name.len > 0 ? f->debug_name : f->name;
	site.decl_file = f->decl_file;
	site.decl_line = f->decl_line;
	if (loc->op == tgOp_Loc) {
		site.call_file = (i32)loc->a;
		site.call_line = (i32)loc->imm;
		site.call_column = (i32)loc->b;
	}
	tg_array_add(&p->inline_sites, site);
	for (isize i = 0; i < f->inline_sites.count; i++) {
		site = f->inline_sites.data[i];
		site.scope += base;
		tg_array_add(&p->inline_sites, site);
	}
	for (isize i = 0; i < f->debug_vars.count; i++) {
		tgDebugVar v = f->debug_vars.data[i];
		v.scope += base;
		if (v.local >= 0) {
			i32 k = v.by_ref ? tg__o3_pointer_param(f, (u32)v.local) : -1;
			if (k >= 0 && k < c->count) {
				// the parameter is the call's copy, and no local holds a pointer to it
				v.by_ref = false;
				v.local = (i32)c->args[k].mem.base;
				v.offset = v.frame_offset_fixup = c->args[k].mem.offset;
			} else {
				v.local += (i32)local;
			}
		}
		tg_array_add(&p->debug_vars, v);
	}
	return base;
}

// dst = &m
TG_INTERNAL void tg__o3_set_address(tgInstr *in, tgMem m) {
	u32 dst = in->dst;
	bool copy = m.kind == tgMem_Reg && m.offset == 0;
	*in = tg_instr_t(copy ? tgOp_Copy : tgOp_Lea, tgType_I64);
	in->dst = dst;
	if (copy) in->a = m.base;
	else in->mem = m;
}

// The caller's copy of the callee's instruction. What it read of its own frame or incoming
// arguments for an argument passed in memory, it now reads from the argument.
TG_INTERNAL void tg__o3_move_instr(tgProc *p, tgProc const *f, tgO3Call const *c, tgInstr *in, u32 vreg, u32 local) {
	tgMem m = in->mem;
	if (in->op == tgOp_Lea && m.kind == tgMem_Incoming) {
		i32 k = tg__o3_incoming_param(f, m.offset);
		in->dst += vreg;
		tg__o3_set_address(in, tg_mem_offset(c->args[k].mem, (i64)m.offset - f->abi->params.data[k].stack_offset));
		return;
	}
	if (in->op == tgOp_Load && m.kind == tgMem_Local) {
		i32 k = tg__o3_pointer_param(f, m.base);
		if (k >= 0) {
			in->dst += vreg;
			tg__o3_set_address(in, k == f->sig->count ? c->result : c->args[k].mem);
			return;
		}
	}
	tg_for_each_vreg_slot(p, in, tg__o3_shift_vreg, &vreg);
	if (in->mem.kind == tgMem_Local) in->mem.base += local;
	if (!tg__o3_has_call(in->op)) return;
	// the walk above moved the vregs of the lowered call, this moves the rest
	tgCall *call = &p->calls.data[(isize)in->imm];
	for (isize i = 0; i < call->args.count; i++) tg__o3_shift_mem(&call->args.data[i].mem, 0, local);
	for (isize i = 0; i < call->rets.count; i++) tg__o3_shift_mem(&call->rets.data[i].dst, 0, local);
	if (call->sret_local > 0) call->sret_local += (i32)local;
	if (call->o3 == NULL) return;
	for (i32 i = 0; i < call->o3->count; i++) {
		if (call->o3->args[i].val != 0) call->o3->args[i].val += vreg;
		tg__o3_shift_mem(&call->o3->args[i].mem, vreg, local);
	}
	tg__o3_shift_mem(&call->o3->result, vreg, local);
}

// Replaces the call at `at` in b by q's body. What follows the call goes to a new block, which is
// returned; q's block i is p's block *first + i.
TG_INTERNAL tgBlock *tg__o3_splice(tgO3Inline *I, tgBlock *b, isize at, tgO3Proc const *q, i32 *first) {
	tgProc *p = I->p;
	tgProc const *f = &q->p;
	tgO3Call const *c = p->calls.data[(isize)b->instrs.data[at].imm].o3;
	tgInstr loc;
	i32 scope = tg__o3_place(b, at, &loc);
	I->cost += q->cost;
	I->added_locals += q->local_bytes;
	I->changed = true;

	tgBlock *rest = tg_new_block(p);
	rest->placed = true;
	rest->cold = b->cold;
	rest->debug_scope = scope;
	rest->sw = b->sw;
	if (rest->sw != 0) p->switches.data[rest->sw - 1].at = rest->index;
	b->sw = 0;
	if (loc.op == tgOp_Loc) tg_array_add(&rest->instrs, loc);
	tg_array_add_elems(&rest->instrs, &b->instrs.data[at+1], b->instrs.count - at - 1);
	b->instrs.count = at;

	u32 vreg = (u32)p->vregs.count, local = (u32)p->locals.count;
	tg_array_add_elems(&p->vregs, f->vregs.data, f->vregs.count);
	tg_array_add_elems(&p->locals, f->locals.data, f->locals.count);
	tg__o3_add_infos(p, q, vreg);
	i32 scopes = tg__o3_add_debug(p, q, c, local, scope, &loc);
	p->call_align = tg_max(p->call_align, f->call_align);
	i32 base = *first = tg__o3_add_blocks(p, q);
	i32 sw_base = (i32)p->switches.count, sw_first = (i32)p->sw_values.count;
	tg_array_add_elems(&p->sw_values, f->sw_values.data, f->sw_values.count);
	for (isize i = 0; i < f->sw_targets.count; i++) tg_array_add(&p->sw_targets, f->sw_targets.data[i] + base);
	for (isize i = 0; i < f->switches.count; i++) {
		tgSwitch sw = f->switches.data[i];
		sw.v += vreg;
		sw.first += sw_first;
		sw.def += base;
		sw.at += base;
		sw.chain += base;
		tg_array_add(&p->switches, sw);
	}

	p->curr = b;
	for (i32 i = 0; i < c->count; i++) {
		if (f->abi->params.data[i].kind != tgArg_Direct) continue; // tg__o3_move_instr
		tyg_type const *t = f->sig->params[i];
		tgMem to = tg_mem(tgMem_Local, (u32)f->param_locals.data[i] + local, 0);
		if (c->args[i].val != 0) tg_store(p, tg_t_scalar(t), to, c->args[i].val);
		else tg_memcopy(p, to, c->args[i].mem, t->size);
	}
	tg_jump(p, p->blocks.data[base + f->blocks.data[0]->index]);

	for (isize bi = 0; bi < f->blocks.count; bi++) {
		tgBlock *n = p->blocks.data[base + f->blocks.data[bi]->index];
		n->debug_scope += scopes;
		n->cold = n->cold || b->cold;
		if (n->sw != 0) n->sw += sw_base;
		for (isize ii = 0; ii < n->instrs.count; ii++) {
			tgInstr *in = &n->instrs.data[ii];
			if (in->op == tgOp_Nop && in->imm == 2) in->imm = 0; // the end of the callee's prologue
			if (in->op == tgOp_Scope) in->imm += scopes;
			tg__o3_move_instr(p, f, c, in, vreg, local);
		}
		tgInstr const last = *tg_array_last(&n->instrs);
		if (last.op != tgOp_Ret) continue;
		tgO3Call const *r = p->calls.data[(isize)last.imm].o3;
		n->instrs.count--;
		p->curr = n;
		if (r->count > 0 && c->ret != NULL && !f->abi->has_sret) {
			tgType t = tg_t_scalar(c->ret);
			if (t != tgType_None && r->args[0].val != 0) {
				tg_store(p, t, c->result, r->args[0].val);
			} else if (r->args[0].mem.kind == tgMem_Local && c->result.kind == tgMem_Local) {
				tg_memcopy(p, c->result, r->args[0].mem, c->ret->size);
			} else {
				// both may name the caller's memory
				tg_memmove(p, c->result, r->args[0].mem, c->ret->size);
			}
		}
		tg_jump(p, rest);
	}
	return rest;
}

// Adds b to the order, with the bodies its calls are replaced by.
TG_INTERNAL void tg__o3_inline_block(tgO3Inline *I, tgBlock *b, tgO3Proc const *peeled, i32 level, i32 *peel_cost) {
	tg_array_add(&I->order, b);
	for (isize ii = 0; ii < b->instrs.count; ii++) {
		if (b->instrs.data[ii].op != tgOp_Call) continue;
		i32 spent = 0; // by the levels of this call
		i32 *total = peeled != NULL ? peel_cost : &spent;
		tgO3Proc *q = tg__o3_callee(I, b, ii, peeled, level, *total);
		if (q == NULL) continue;
		i32 first = 0;
		*total += q->cost;
		tgBlock *rest = tg__o3_splice(I, b, ii, q, &first);
		for (isize i = 0; i < q->p.blocks.count; i++) {
			tgBlock *n = I->p->blocks.data[first + q->p.blocks.data[i]->index];
			if (q->recursive) tg__o3_inline_block(I, n, q, level + 1, total);
			else tg_array_add(&I->order, n);
		}
		b = rest;
		tg_array_add(&I->order, b);
		ii = -1;
	}
}

// Replaces calls of q by the callees' bodies.
TG_INTERNAL void tg__o3_inline_proc(tgModule *m, tgO3Proc *q, i32 const *by_sym) {
	bool any = false;
	for (isize i = 0; i < q->callees.count && !any; i++) {
		i32 k = by_sym[q->callees.data[i]];
		if (k == 0) continue;
		tgO3Proc const *c = &m->o3_procs.data[k-1];
		any = c != q && c->can_inline && c->cost <= TG_O3_CALLEE_COST;
	}
	if (!any || !q->takes_calls || q->cost > TG_O3_CALLER_COST) return;
	if (tg__o3_frame_bound(&q->p) > TG_MAX_FRAME/2) return; // stay clear of what the lowering refuses
	tgO3Inline I;
	memset(&I, 0, sizeof(I));
	I.p = tg__o3_unpack(m, q);
	I.self = q;
	I.by_sym = by_sym;
	I.cost = q->cost;
	I.order.arena = &m->proc_arena;
	for (isize i = 0; i < I.p->order.count; i++) tg__o3_inline_block(&I, I.p->order.data[i], NULL, 0, NULL);
	if (!I.changed) return;
	I.p->order = I.order;
	// a store that a callee made through a pointer, its result's too, is now a store of this
	// procedure's own, which neither guarantee allows
	for (isize i = 0; i < I.p->locals.count; i++) I.p->locals.data[i].aliasing = 0;
	I.p->has_local_aliasing = false;
	TG_CHECK_IR_AFTER(I.p, "tg__o3_inline_proc");
	u8 state = q->state;
	bool had_func = q->had_func;
	tg__o3_pack(I.p, q);
	q->state = state;
	q->had_func = had_func;
}

typedef struct tgO3Visit { i32 proc; isize next; } tgO3Visit;
TG_ARRAY(tgO3VisitArray, tgO3Visit);

// Visits the call graph callees first, so a body is final before it is copied.
TG_INTERNAL void tg__o3_inline_all(tgModule *m) {
	i32 *by_sym = tg_alloc_items(&m->o3_arena, i32, m->symbols.count);
	for (isize i = 0; i < m->o3_procs.count; i++) by_sym[m->o3_procs.data[i].p.sym] = (i32)i + 1;
	tgO3VisitArray stack;
	memset(&stack, 0, sizeof(stack));
	for (isize i = 0; i < m->o3_procs.count; i++) {
		if (m->o3_procs.data[i].state != 0) continue;
		tgO3Visit v = {(i32)i, 0};
		tg_array_add(&stack, v);
		m->o3_procs.data[i].state = 1;
		while (stack.count > 0) {
			tgO3Visit *top = tg_array_last(&stack);
			tgO3Proc *q = &m->o3_procs.data[top->proc];
			if (top->next == q->callees.count) {
				tg__o3_inline_proc(m, q, by_sym);
				q->state = 2;
				stack.count--;
				continue;
			}
			i32 k = by_sym[q->callees.data[top->next++]];
			if (k == 0 || m->o3_procs.data[k-1].state != 0) continue;
			m->o3_procs.data[k-1].state = 1;
			v.proc = k-1;
			tg_array_add(&stack, v);
		}
	}
	tg_array_free(&stack);
}

////////////////////////////////////////////////////////////////
// Unrolling
////////////////////////////////////////////////////////////////

// The loop `while (i < n) { body; i++; }`, whose one exit is the test in its head, gets a second
// one in front, that runs while at least `count` rounds are left and does them one after the
// other, without the tests between them. The old loop does the rest. The rounds stay in order, so
// floating point results do not change.

typedef struct tgO3Loop {
	i32    head, count; // places, see tgOptLoop
	i32    body;        // the block after the test, by index
	u32    local;       // i
	tgType type;
	tgCond cond;        // tgCond_SLT, tgCond_ULT or tgCond_NE: i <cond> n
	u32    n;           // a vreg from outside the loop, or a constant's
	i64    k;
	bool   is_k;
	i32    rounds;
} tgO3Loop;

TG_INTERNAL bool tg__o3_loop_op(tgInstr const *in) {
	if (in->flags & tgInstrFlag_Volatile) return false;
	if (tg_op_is_pure(in->op)) return true;
	switch (in->op) {
	case tgOp_Nop:
	case tgOp_Loc:
	case tgOp_Scope:
	case tgOp_Load:
	case tgOp_Store:
	case tgOp_MemCopy:
	case tgOp_MemMove:
	case tgOp_MemZero:
	case tgOp_SDiv:
	case tgOp_UDiv:
	case tgOp_SRem:
	case tgOp_URem:
	case tgOp_Sqrt:
	case tgOp_Bswap:
	case tgOp_Popcount:
	case tgOp_Ctz:
	case tgOp_Clz:
	case tgOp_AddOvf:
	case tgOp_SubOvf:
	case tgOp_MulOvf:
	case tgOp_MulHiU:
	case tgOp_Jump:
	case tgOp_Branch:
		return true;
	}
	return false;
}

TG_INTERNAL tgCond tg__o3_swap_cond(tgCond c) {
	switch (c) {
	case tgCond_SGT: return tgCond_SLT;
	case tgCond_UGT: return tgCond_ULT;
	case tgCond_SLT: return tgCond_SGT;
	case tgCond_ULT: return tgCond_UGT;
	}
	return c;
}

TG_INTERNAL tgCond tg__o3_negate_cond(tgCond c) {
	switch (c) {
	case tgCond_EQ:  return tgCond_NE;
	case tgCond_SGE: return tgCond_SLT;
	case tgCond_UGE: return tgCond_ULT;
	case tgCond_SLE: return tgCond_SGT;
	case tgCond_ULE: return tgCond_UGT;
	}
	return tgCond_EQ; // no test of a counted loop
}

// Whether v reads the whole of a local that only named accesses reach.
TG_INTERNAL bool tg__o3_reads_local(tgOpt const *O, tgInstr const *d, u32 *local) {
	if (d == NULL || d->op != tgOp_Load || d->mem.kind != tgMem_Local || d->mem.offset != 0 || O->esc[d->mem.base]) return false;
	*local = d->mem.base;
	return true;
}

// Whether the loop l is one to unroll. def: per vreg, its instruction when it is in the loop.
TG_INTERNAL bool tg__o3_match_loop(tgOpt *O, tgOptLoop const *l, tgInstr const **def, tgO3Loop *u) {
	tgProc *p = O->p;
	i32 h = l->head, end = l->head + l->count;
	if (l->count < 2) return false;
	tgBlock *head = O->b[h];
	tgInstr const *test = tg__opt_last(head);
	i32 latches = 0, cost = 0;
	if (test->op != tgOp_Branch) return false;
	for (i32 k = O->pred_start[h]; k < O->pred_start[h+1]; k++) latches += O->preds[k] >= h && O->preds[k] < end;
	if (latches != 1) return false;
	for (i32 i = h; i < end; i++) {
		tgBlock const *b = O->b[i];
		if (b->sw != 0 || b->sw_chain) return false;
		for (i32 s = 2*i; s < 2*i + 2; s++) {
			i32 y = O->succ[s];
			if (i == h || y < 0) continue;
			if (y < h || y >= end) return false; // another exit
			if (y != h && y <= i) return false;  // a cycle in the body, which no natural loop covers
		}
		if (i != h && tg__opt_last(O->b[i])->op != tgOp_Jump && tg__opt_last(O->b[i])->op != tgOp_Branch) return false;
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr const *in = &b->instrs.data[ii];
			if (!tg__o3_loop_op(in)) return false;
			if (i == h && in->op != tgOp_Load && !tg_op_is_pure(in->op) && in != test && in->op != tgOp_Nop && in->op != tgOp_Loc && in->op != tgOp_Scope) return false;
			if (i != h) cost += tg__o3_counts(in->op) && in->op != tgOp_Jump;
			if (in->dst != 0) def[in->dst] = in;
			if (tg_op_is_ovf(in->op)) def[in->c] = in;
		}
	}
	if (cost > TG_O3_LOOP_COST) return false;
	u->head = h;
	u->count = l->count;
	u->rounds = cost > TG_O3_LOOP_COST_4 ? 2 : 4;

	// the test
	i32 yes = O->pos[test->imm], no = O->pos[test->c];
	bool yes_in = yes > h && yes < end, no_in = no > h && no < end;
	tgInstr const *cmp = def[test->a];
	if (yes_in == no_in || cmp == NULL || cmp->op != tgOp_ICmp) return false;
	u->body = yes_in ? (i32)test->imm : (i32)test->c;
	u->type = cmp->type;
	if (u->type != tgType_I32 && u->type != tgType_I64) return false;
	tgCond cond = yes_in ? cmp->aux : tg__o3_negate_cond(cmp->aux);
	u32 i = cmp->a, n = cmp->b;
	if (!tg__o3_reads_local(O, def[i], &u->local)) {
		tg_swap(u32, i, n);
		cond = tg__o3_swap_cond(cond);
		if (!tg__o3_reads_local(O, def[i], &u->local)) return false;
	}
	if (def[i]->type != u->type || (cond != tgCond_SLT && cond != tgCond_ULT && cond != tgCond_NE)) return false;
	u->cond = cond;
	u->n = n;
	u->is_k = tg_known(p, n, &u->k);
	if (!u->is_k && def[n] != NULL) return false;

	// i's one write in the loop is i + 1, in a block every round runs
	bool found = false;
	for (i32 k = O->pred_start[h]; k < O->pred_start[h+1]; k++) if (O->preds[k] >= h && O->preds[k] < end) latches = O->preds[k];
	for (i32 bi = h; bi < end; bi++) {
		tgBlock const *b = O->b[bi];
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr const *in = &b->instrs.data[ii];
			if (in->op == tgOp_MemCopy || in->op == tgOp_MemMove) {
				if (tg__opt_points_to(O, in->a) == (i32)u->local) return false;
				continue;
			}
			if ((in->op != tgOp_Store && in->op != tgOp_MemZero) || in->mem.kind != tgMem_Local || in->mem.base != u->local) continue;
			if (found || in->op != tgOp_Store || in->type != u->type || in->mem.offset != 0 || !tg__opt_dom(O, bi, latches)) return false;
			tgInstr const *add = def[in->a];
			u32 from = 0;
			i64 one = 0;
			if (add == NULL || add->op != tgOp_Add || add->type != u->type) return false;
			u32 x = add->a, y = add->b;
			if (tg_known(p, x, &one)) tg_swap(u32, x, y);
			if (!tg_known(p, y, &one) || one != 1) return false;
			if (def[x] == NULL || def[x]->type != u->type || !tg__o3_reads_local(O, def[x], &from) || from != u->local) return false;
			found = true;
		}
	}
	return found;
}

typedef struct tgO3Rename { tgProc *p; u32 *to; tgU32Array *made; } tgO3Rename;

TG_INTERNAL void tg__o3_rename(void *ctx, u32 *slot, bool is_def) {
	tgO3Rename *R = (tgO3Rename *)ctx;
	u32 v = *slot;
	if (v == 0) return;
	if (!is_def) {
		if (R->to[v] != 0) *slot = R->to[v];
		return;
	}
	u32 n = tg_new_vreg(R->p, R->p->vregs.data[v]);
	tgVregInfo info = R->p->vinfo.data[v];
	info.kbase = info.suma = info.sumb = 0;
	R->p->vinfo.data[n] = info;
	R->to[v] = n;
	tg_array_add(R->made, v);
	*slot = n;
}

TG_INTERNAL tgBlock *tg__o3_loop_block(tgProc *p, tgBlock const *like, tgBlockPtrArray *out) {
	tgBlock *b = tg_new_block(p);
	b->placed = true;
	b->cold = like->cold;
	b->debug_scope = like->debug_scope;
	tg_array_add(out, b);
	return b;
}

// Puts the unrolled loop of u in `out`, to go before u's head. The first block is its way in.
TG_INTERNAL void tg__o3_unroll_loop(tgOpt *O, tgO3Loop const *u, u32 *to, tgBlockPtrArray *out) {
	tgProc *p = O->p;
	tgBlock *head = O->b[u->head];
	tgType t = u->type;
	i32 rounds = u->rounds;
	i32 *at = tg_alloc_items(O->a, i32, u->count); // this round's copy of each block, by index

	tgBlock *in = tg__o3_loop_block(p, head, out);
	p->curr = in;
	u32 limit = 0, n = 0;
	i64 low = u->cond == tgCond_SLT ? tg_fold_norm(t, (i64)(1ull << (8*tg_type_size(t) - 1))) : 0;
	n = u->is_k ? tg_iconst(p, t, u->k) : u->n;
	if (u->cond != tgCond_NE) {
		// i < n and (unsigned)(n - i) >= rounds is i < n - (rounds-1), when that does not wrap;
		// when it would, no i passes
		u32 less = tg_binop(p, tgOp_Sub, t, n, tg_iconst(p, t, rounds - 1));
		u32 wraps = tg_cmp(p, u->cond, t, n, tg_iconst(p, t, tg_fold_norm(t, (i64)((u64)low + (u64)(rounds - 1)))));
		limit = tg_select(p, t, wraps, tg_iconst(p, t, low), less);
	}
	tgBlock *guard = tg__o3_loop_block(p, head, out);
	tg_jump(p, guard);
	p->curr = guard;
	tgInstr load = tg_instr_t(tgOp_Load, t);
	load.dst = tg_new_vreg(p, t);
	load.mem = tg_mem(tgMem_Local, u->local, 0);
	tg_emit(p, load);
	u32 enough = u->cond != tgCond_NE ? tg_cmp(p, u->cond, t, load.dst, limit)
	                                  : tg_cmp(p, tgCond_UGE, t, tg_binop(p, tgOp_Sub, t, n, load.dst), tg_iconst(p, t, rounds));

	tgBlock *next = tg__o3_loop_block(p, head, out);
	tg_branch(p, enough, next, head);
	tgU32Array made;
	tg_array_make(O->a, &made, 0);
	for (i32 r = 0; r < rounds; r++) {
		at[0] = next->index;
		for (i32 i = 1; i < u->count; i++) at[i] = tg__o3_loop_block(p, O->b[u->head + i], out)->index;
		next = r + 1 < rounds ? tg__o3_loop_block(p, head, out) : guard;
		tgO3Rename R;
		R.p = p;
		R.to = to;
		R.made = &made;
		for (i32 i = 0; i < u->count; i++) {
			tgBlock const *from = O->b[u->head + i];
			tgBlock *b = p->blocks.data[at[i]];
			tg_array_reserve(&b->instrs, from->instrs.count);
			for (isize ii = 0; ii < from->instrs.count; ii++) {
				tgInstr c = from->instrs.data[ii];
				if (c.op == tgOp_Nop) continue;
				if (i == 0 && c.op == tgOp_Branch) tg__opt_set_jump(&c, u->body);
				if (c.op == tgOp_Jump || c.op == tgOp_Branch) {
					i32 y = O->pos[c.imm] - u->head;
					c.imm = y == 0 ? next->index : at[y];
				}
				if (c.op == tgOp_Branch) {
					i32 z = O->pos[c.c] - u->head;
					c.c = (u32)(z == 0 ? next->index : at[z]);
				}
				tg_for_each_vreg_slot(p, &c, tg__o3_rename, &R);
				tg_array_add(&b->instrs, c);
			}
		}
		for (isize i = 0; i < made.count; i++) to[made.data[i]] = 0;
		made.count = 0;
	}
	p->curr = NULL;
}

// Unrolls the innermost loops that fit. Returns whether there was one.
TG_INTERNAL bool tg__o3_unroll(tgProc *p) {
	if (p->naked || p->order.count == 0 || p->order.count > TG_OPT_MAX_BLOCKS) return false;
	for (isize i = 0; i < p->calls.count; i++) if (p->calls.data[i].returns_twice) return false;
	tgOpt O;
	memset(&O, 0, sizeof(O));
	O.p = p;
	O.a = tg_proc_arena(p);
	tg__opt_cfg(&O);
	if (O.loops.count == 0 || !tg__opt_verify(&O)) return false;
	tg__opt_commit(&O);
	tg__opt_scan_locals(&O);
	bool *outer = tg_alloc_items(O.a, bool, O.loops.count);
	for (isize i = 0; i < O.loops.count; i++) if (O.loops.data[i].parent >= 0) outer[O.loops.data[i].parent] = true;
	tgBlockPtrArray *before = tg_alloc_items(O.a, tgBlockPtrArray, O.bc);
	tgInstr const **def = tg_alloc_items(O.a, tgInstr const *, p->vregs.count);
	u32 *to = tg_alloc_items(O.a, u32, p->vregs.count);
	bool any = false;
	for (isize i = 0; i < O.loops.count; i++) {
		tgOptLoop const *l = &O.loops.data[i];
		tgO3Loop u;
		memset(&u, 0, sizeof(u));
		if (outer[i] || l->head == 0) continue;
		bool match = tg__o3_match_loop(&O, l, def, &u);
		for (i32 k = l->head; k < l->head + l->count; k++) {
			tgInstrArray const *is = &O.b[k]->instrs;
			for (isize ii = 0; ii < is->count; ii++) {
				def[is->data[ii].dst] = NULL;
				if (tg_op_is_ovf(is->data[ii].op)) def[is->data[ii].c] = NULL;
			}
		}
		if (!match) continue;
		if (u.is_k && u.cond != tgCond_NE && u.k >= 0 && u.k < 2*u.rounds) continue; // too few rounds
		before[l->head].arena = O.a;
		tg__o3_unroll_loop(&O, &u, to, &before[l->head]);
		i32 head = O.b[l->head]->index, in = before[l->head].data[0]->index;
		for (i32 k = O.pred_start[l->head]; k < O.pred_start[l->head+1]; k++) {
			i32 x = O.preds[k];
			if (x >= l->head && x < l->head + l->count) continue;
			tgInstr *last = tg__opt_last(O.b[x]);
			if (last->imm == head) last->imm = in;
			if (last->op == tgOp_Branch && last->c == (u32)head) last->c = (u32)in;
		}
		any = true;
	}
	if (!any) return false;
	tgBlockPtrArray order;
	tg_array_make_cap(O.a, &order, 0, O.bc + 64);
	for (i32 i = 0; i < O.bc; i++) {
		for (isize k = 0; k < before[i].count; k++) tg_array_add(&order, before[i].data[k]);
		tg_array_add(&order, O.b[i]);
	}
	p->order = order;
	return true;
}

////////////////////////////////////////////////////////////////
// The flush
////////////////////////////////////////////////////////////////

// Optimizes and lowers the queued procedures, in the order they were defined. On failure the
// error is set and the procedures refused are undefined again.
TG_INTERNAL bool tg_o3_flush(tgModule *m) {
	if (m->o3_procs.count == 0) return true;
	bool ok = true;
	TG_STAGE(m, "tinygen: o3 inline");
	tg__o3_inline_all(m);
	TG_STAGE_END(m);
	for (isize i = 0; i < m->o3_procs.count; i++) {
		tgProc *p = tg__o3_unpack(m, &m->o3_procs.data[i]);
		TG_STAGE(m, "tinygen: opt_o3");
		tg_opt_o2_proc(p);
		TG_CHECK_IR_AFTER(p, "tg_opt_o2_proc");
		if (tg__o3_unroll(p)) {
			TG_CHECK_IR_AFTER(p, "tg__o3_unroll");
			tg_opt_o2_proc(p);
			TG_CHECK_IR_AFTER(p, "tg_opt_o2_proc after unrolling");
		}
		TG_STAGE_END(m);
		if (tg_finish_proc(p)) continue;
		m->symbols.data[p->sym].section = tgSection_Undef;
		if (!m->o3_procs.data[i].had_func) m->symbols.data[p->sym].flags &= (u16)~tgSymbolFlag_Func;
		tg_set_error(m, "%.*s: %s", (int)p->name.len, p->name.text, p->fail_reason);
		ok = false;
	}
	tg_array_free(&m->o3_procs);
	tg_arena_free(&m->o3_arena);
	tg_arena_reset(&m->proc_arena);
	return ok;
}
