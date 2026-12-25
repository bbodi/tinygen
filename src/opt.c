// The passes TYG_OPT_O2 and TYG_OPT_O3 add in front of those in analysis.c, over one procedure's
// IR: balanced switches, the control flow graph with its dominators and loops, small aggregates
// split into scalars, copies built in place, a walk of the dominator tree that reuses values and
// folds branches, and loop invariant code motion. tyg_proc_end (build.c) calls tg_opt_o2_proc.
//
// They keep what tg_check_ir checks. A vreg's one definition dominates its reads; a procedure
// that breaks this, or that calls setjmp, is left as it is. The locals stay locals: the register
// allocator gives those whose address nothing takes a register.

// The builder's folding (ir.c).
TG_INTERNAL u64      tg_width_mask(tgType t);
TG_INTERNAL i64      tg_fold_norm(tgType t, i64 v);
TG_INTERNAL bool     tg_known(tgProc *p, u32 v, i64 *out);
TG_INTERNAL void     tg_note_umax(tgProc *p, u32 v, u64 umax);
TG_INTERNAL bool     tg_is_pow2_u64(u64 v, u32 *log2);
TG_INTERNAL tgBlock *tg_new_block(tgProc *p);
TG_INTERNAL tgInstr  tg_instr_t(tgOp op, tgType type);
TG_INTERNAL u32      tg_binop(tgProc *p, tgOp op, tgType t, u32 a, u32 b);
TG_INTERNAL u32      tg_unop(tgProc *p, tgOp op, tgType t, u32 a);
TG_INTERNAL i32      tg_fold_cmp(tgProc *p, tgCond cond, tgType t, u32 a, u32 b);
TG_INTERNAL u32      tg_convop(tgProc *p, tgOp op, tgType dst, tgType src, u32 a);
TG_INTERNAL i32      tg_add_local_raw(tgProc *p, i64 size, i64 align);

enum {
	TG_OPT_MAX_BLOCKS = 4096, // past it only the switches are lowered
	TG_OPT_AGG_SIZE   = 32,   // the largest local split into scalars
	TG_OPT_AGG_SLOTS  = 8,
	TG_OPT_NO_ITEM    = INT32_MIN,
};

// A natural loop, its blocks at [head, head + count) in the order. Inner loops come first.
typedef struct tgOptLoop {
	i32 head, count, parent;
	i32 first, last; // while ordering: its blocks (>= 0) and inner loops (~loop)
} tgOptLoop;
TG_ARRAY(tgOptLoopArray, tgOptLoop);

// A vreg that is the address of a local or of the incoming arguments, plus an offset.
typedef struct tgOptLea { tgMem mem; i32 uses, copies; } tgOptLea;
TG_ARRAY(tgOptLeaArray, tgOptLea);

typedef struct tgOpt {
	tgProc *       p;
	tgArena *      a;
	// the graph; a place is a block's index in `b`, dominators and loop heads first
	i32            bc;
	tgBlock **     b;
	i32 *          pos;                // block index -> place, or -1
	i32 *          succ;               // two per place, or -1
	i32 *          pred_start, *preds; // places, one per edge
	i32 *          idom;
	i32 *          tin, *size;         // the dominator tree in preorder, and its subtrees' sizes
	i32 *          loop_of;            // the innermost loop, or -1
	tgOptLoopArray loops;
	// per local
	bool *         esc;  // memory another access may reach, or a volatile one
	bool *         dbg;  // a debug variable's
	i32 *          nwr;  // the writes, the prologue's too
	i32 *          nref; // the instructions and call operands naming it, through a lea too
	tgI32Array     lea;  // vreg -> 1 + its entry in `leas`, or 0
	tgOptLeaArray  leas;
	tgInstrArray   out;  // the block being rebuilt
} tgOpt;

TG_INTERNAL tgInstr *tg__opt_last(tgBlock *b) { return &b->instrs.data[b->instrs.count-1]; }

// The blocks b's terminator names.
TG_INTERNAL i32 tg__opt_targets(tgBlock *b, i32 t[2]) {
	tgInstr const *in = tg__opt_last(b);
	if (in->op == tgOp_Jump) {
		t[0] = (i32)in->imm;
		return 1;
	}
	if (in->op != tgOp_Branch) return 0;
	t[0] = (i32)in->imm;
	t[1] = (i32)in->c;
	return 2;
}

TG_INTERNAL void tg__opt_set_jump(tgInstr *in, i32 target) {
	*in = tg_instr(tgOp_Jump);
	in->imm = target;
}

TG_INTERNAL void tg__opt_set_instrs(tgBlock *b, tgInstrArray const *out) {
	tg_array_resize(&b->instrs, out->count);
	if (out->count) memcpy(b->instrs.data, out->data, (usize)out->count * sizeof(out->data[0]));
}

TG_INTERNAL bool tg__opt_arg_in_mem(tgCallArg const *arg) {
	return arg->kind != tgCallArg_Gpr && arg->kind != tgCallArg_Xmm && arg->kind != tgCallArg_Stack;
}

////////////////////////////////////////////////////////////////
// Switches
////////////////////////////////////////////////////////////////

// The chain of equality tests a tyg_branch_table makes becomes a binary search with two tests at
// most in each leaf.

typedef struct tgOptCase { i64 value; i32 target; i32 order; } tgOptCase;
TG_ARRAY(tgOptCaseArray, tgOptCase);

TG_INTERNAL int tg__opt_case_cmp(void const *a, void const *b) {
	tgOptCase const *x = (tgOptCase const *)a;
	tgOptCase const *y = (tgOptCase const *)b;
	if (x->value != y->value) return x->value < y->value ? -1 : 1;
	return x->order < y->order ? -1 : x->order > y->order;
}

typedef struct tgOptSwitch {
	tgProc *        p;
	u32             v;
	tgType          t;
	i32             def, scope;
	tgInstr         loc;  // the line of the switch, or a Nop
	tgOptCase *     cases;
	tgBlockPtrArray made; // the new blocks, in order
} tgOptSwitch;

TG_INTERNAL void tg__opt_test(tgOptSwitch *S, tgBlock *b, tgCond cc, i64 k, i32 yes, i32 no) {
	tgInstr in = tg_instr_t(tgOp_IConst, S->t);
	in.dst = tg_new_vreg(S->p, S->t);
	in.imm = k;
	S->p->vinfo.data[in.dst].is_k = true;
	S->p->vinfo.data[in.dst].k = k;
	tg_array_add(&b->instrs, in);
	tgInstr c = tg_instr_t(tgOp_ICmp, S->t);
	c.aux = cc;
	c.a = S->v;
	c.b = in.dst;
	c.dst = tg_new_vreg(S->p, tgType_I8);
	tg_note_umax(S->p, c.dst, 1);
	tg_array_add(&b->instrs, c);
	tgInstr br = tg_instr(tgOp_Branch);
	br.a = c.dst;
	br.imm = yes;
	br.c = (u32)no;
	tg_array_add(&b->instrs, br);
}

TG_INTERNAL tgBlock *tg__opt_switch_block(tgOptSwitch *S) {
	tgBlock *b = tg_new_block(S->p);
	b->placed = true;
	b->debug_scope = S->scope;
	if (S->loc.op == tgOp_Loc) tg_array_add(&b->instrs, S->loc); // the block may land after a case's body
	tg_array_add(&S->made, b);
	return b;
}

// The cases [lo, hi), from the end of b on. The depth is the logarithm of their count.
TG_INTERNAL void tg__opt_search(tgOptSwitch *S, tgBlock *b, isize lo, isize hi) {
	tgOptCase const *c = S->cases;
	if (hi - lo == 1) {
		tg__opt_test(S, b, tgCond_EQ, c[lo].value, c[lo].target, S->def);
		return;
	}
	if (hi - lo == 2) {
		tgBlock *next = tg__opt_switch_block(S);
		tg__opt_test(S, b, tgCond_EQ, c[lo].value, c[lo].target, next->index);
		tg__opt_test(S, next, tgCond_EQ, c[lo+1].value, c[lo+1].target, S->def);
		return;
	}
	isize mid = lo + (hi - lo)/2;
	tgBlock *below = tg__opt_switch_block(S);
	tg__opt_search(S, below, lo, mid);
	tgBlock *above = tg__opt_switch_block(S);
	tg__opt_test(S, b, tgCond_SLT, c[mid].value, below->index, above->index);
	tg__opt_search(S, above, mid, hi);
}

// The last tgOp_Loc in the first n instructions of b, or a Nop.
TG_INTERNAL tgInstr tg__opt_loc_before(tgBlock const *b, isize n) {
	while (n > 0) if (b->instrs.data[--n].op == tgOp_Loc) return b->instrs.data[n];
	return tg_instr(tgOp_Nop);
}

// The test ending b when it is `v == constant`: its compare's place, or -1.
TG_INTERNAL isize tg__opt_eq_test(tgProc *p, tgBlock *b, u32 v, i64 *k) {
	tgInstr const *br = tg__opt_last(b);
	if (br->op != tgOp_Branch) return -1;
	for (isize i = b->instrs.count-2; i >= 0; i--) {
		tgInstr const *in = &b->instrs.data[i];
		if (in->op == tgOp_ICmp && in->dst == br->a) {
			return in->aux == tgCond_EQ && in->a == v && tg_known(p, in->b, k) ? i : -1;
		}
		if (in->op != tgOp_Nop && in->op != tgOp_Loc && in->op != tgOp_Scope && in->op != tgOp_IConst) return -1;
	}
	return -1;
}

TG_INTERNAL void tg__opt_switches(tgProc *p) {
	bool any = false;
	for (isize i = 0; i < p->switches.count && !any; i++) any = p->switches.data[i].n >= 4;
	if (!any) return;
	tgArena *a = tg_proc_arena(p);
	i32 *npred = tg_alloc_items(a, i32, p->blocks.count);
	for (isize i = 0; i < p->order.count; i++) {
		i32 t[2];
		i32 n = tg__opt_targets(p->order.data[i], t);
		for (i32 k = 0; k < n; k++) npred[t[k]]++;
	}
	tgBlockPtrArray *made = tg_alloc_items(a, tgBlockPtrArray, p->blocks.count); // by the block each search starts in
	isize old_blocks = p->blocks.count;
	any = false;
	for (isize si = 0; si < p->switches.count; si++) {
		tgSwitch const sw = p->switches.data[si];
		if (sw.n < 4 || sw.nchain != sw.n - 1) continue;
		tgBlock *at = p->blocks.data[sw.at], *b = at;
		if (!at->placed) continue;
		tgOptCaseArray cases;
		tg_array_make_cap(a, &cases, 0, sw.n);
		isize first = -1;
		for (i32 i = 0; i < sw.n; i++) {
			tgOptCase c;
			isize test = tg__opt_eq_test(p, b, sw.v, &c.value);
			if (test < 0) break;
			if (i == 0) first = test;
			c.target = (i32)tg__opt_last(b)->imm;
			c.order = i;
			i32 next = (i32)tg__opt_last(b)->c;
			tg_array_add(&cases, c);
			if (i + 1 == sw.n) break;
			b = p->blocks.data[sw.chain + i];
			if (next != b->index || !b->placed || npred[next] != 1) break;
		}
		if (cases.count != sw.n) continue;
		tgOptSwitch S;
		memset(&S, 0, sizeof(S));
		S.p = p;
		S.v = sw.v;
		S.t = p->vregs.data[sw.v];
		S.def = (i32)tg__opt_last(b)->c;
		S.scope = at->debug_scope;
		for (isize i = first; i >= 0; i--) {
			if (at->instrs.data[i].op == tgOp_Scope) {
				S.scope = (i32)at->instrs.data[i].imm;
				break;
			}
		}
		S.loc = tg__opt_loc_before(at, first);
		if (S.loc.op != tgOp_Loc) S.loc = tg__opt_loc_before(p->blocks.data[sw.chain], p->blocks.data[sw.chain]->instrs.count);
		S.made.arena = a;
		tg_sort(cases.data, cases.count, tg__opt_case_cmp);
		isize n = 0; // of equal values the first test wins
		for (isize i = 0; i < cases.count; i++) {
			if (n == 0 || cases.data[n-1].value != cases.data[i].value) cases.data[n++] = cases.data[i];
		}
		S.cases = cases.data;
		at->instrs.data[first] = tg_instr(tgOp_Nop);
		at->instrs.count--;
		tg__opt_search(&S, at, 0, n);
		for (i32 i = 0; i < sw.nchain; i++) p->blocks.data[sw.chain + i]->placed = false;
		made[at->index] = S.made;
		any = true;
	}
	if (!any) return;
	tgBlockPtrArray order;
	tg_array_make_cap(a, &order, 0, p->order.count);
	for (isize i = 0; i < p->order.count; i++) {
		tgBlock *b = p->order.data[i];
		if (!b->placed) continue;
		tg_array_add(&order, b);
		if (b->index >= old_blocks) continue;
		for (isize k = 0; k < made[b->index].count; k++) tg_array_add(&order, made[b->index].data[k]);
	}
	p->order = order;
}

////////////////////////////////////////////////////////////////
// The graph
////////////////////////////////////////////////////////////////

TG_INTERNAL bool tg__opt_dom(tgOpt const *O, i32 x, i32 y) {
	return O->tin[x] <= O->tin[y] && O->tin[y] < O->tin[x] + O->size[x];
}

// The successors by place, and from them the predecessors.
TG_INTERNAL void tg__opt_edges(tgOpt *O) {
	i32 n = O->bc;
	O->succ = tg_alloc_items(O->a, i32, 2*n);
	O->pred_start = tg_alloc_items(O->a, i32, n+2);
	for (i32 i = 0; i < n; i++) {
		i32 t[2];
		i32 k = tg__opt_targets(O->b[i], t);
		O->succ[2*i]   = k > 0 ? O->pos[t[0]] : -1;
		O->succ[2*i+1] = k > 1 ? O->pos[t[1]] : -1;
		for (i32 j = 0; j < k; j++) O->pred_start[O->pos[t[j]]+2]++;
	}
	for (i32 i = 0; i < n; i++) O->pred_start[i+2] += O->pred_start[i+1];
	O->preds = tg_alloc_items(O->a, i32, O->pred_start[n+1] + 1);
	for (i32 s = 0; s < 2*n; s++) {
		if (O->succ[s] >= 0) O->preds[O->pred_start[O->succ[s]+1]++] = s/2;
	}
}

// Cooper, Harvey and Kennedy, "A Simple, Fast Dominance Algorithm".
TG_INTERNAL void tg__opt_dominators(tgOpt *O) {
	i32 n = O->bc;
	i32 *idom = O->idom = tg_alloc_items(O->a, i32, n);
	for (i32 i = 1; i < n; i++) idom[i] = -1;
	for (bool changed = true; changed; ) {
		changed = false;
		for (i32 i = 1; i < n; i++) {
			i32 d = -1;
			for (i32 k = O->pred_start[i]; k < O->pred_start[i+1]; k++) {
				i32 x = O->preds[k];
				if (idom[x] < 0) continue;
				if (d < 0) {
					d = x;
					continue;
				}
				while (d != x) {
					while (x > d) x = idom[x];
					while (d > x) d = idom[d];
				}
			}
			if (d != idom[i]) {
				idom[i] = d;
				changed = true;
			}
		}
	}
	O->tin = tg_alloc_items(O->a, i32, n);
	O->size = tg_alloc_items(O->a, i32, n);
	i32 *next = tg_alloc_items(O->a, i32, n);
	for (i32 i = n-1; i > 0; i--) O->size[idom[i]] += ++O->size[i];
	O->size[0]++;
	next[0] = 1;
	for (i32 i = 1; i < n; i++) {
		O->tin[i] = next[idom[i]];
		next[idom[i]] += O->size[i];
		next[i] = O->tin[i] + 1;
	}
}

// The outermost loop found so far around block i, or -1.
TG_INTERNAL i32 tg__opt_outer_loop(tgOpt const *O, i32 i) {
	i32 l = O->loop_of[i];
	while (l >= 0 && O->loops.data[l].parent >= 0) l = O->loops.data[l].parent;
	return l;
}

TG_INTERNAL void tg__opt_loops(tgOpt *O) {
	i32 n = O->bc;
	O->loop_of = tg_alloc_items(O->a, i32, n);
	memset(O->loop_of, 0xff, sizeof(i32) * (usize)n);
	tg_array_make(O->a, &O->loops, 0);
	tgI32Array work;
	tg_array_make(O->a, &work, 0);
	for (i32 h = n-1; h >= 0; h--) {
		work.count = 0;
		for (i32 k = O->pred_start[h]; k < O->pred_start[h+1]; k++) {
			if (tg__opt_dom(O, h, O->preds[k])) tg_array_add(&work, O->preds[k]);
		}
		if (work.count == 0) continue;
		i32 l = (i32)O->loops.count;
		tgOptLoop loop;
		loop.head = h;
		loop.count = 0;
		loop.parent = -1;
		loop.first = loop.last = TG_OPT_NO_ITEM;
		tg_array_add(&O->loops, loop);
		O->loop_of[h] = l;
		while (work.count > 0) {
			i32 x = tg_array_pop(&work);
			i32 in = tg__opt_outer_loop(O, x);
			if (in == l) continue;
			if (in >= 0) {
				O->loops.data[in].parent = l;
				x = O->loops.data[in].head;
			} else {
				O->loop_of[x] = l;
			}
			for (i32 k = O->pred_start[x]; k < O->pred_start[x+1]; k++) tg_array_add(&work, O->preds[k]);
		}
	}
}

TG_INTERNAL void tg__opt_append_item(tgOpt *O, i32 *next_block, i32 *next_loop, i32 *root_last, i32 *root_first, i32 l, i32 item) {
	i32 *first = l < 0 ? root_first : &O->loops.data[l].first;
	i32 *last  = l < 0 ? root_last  : &O->loops.data[l].last;
	if (*last == TG_OPT_NO_ITEM) *first = item;
	else if (*last >= 0) next_block[*last] = item;
	else next_loop[~*last] = item;
	*last = item;
	if (item >= 0) next_block[item] = TG_OPT_NO_ITEM;
	else next_loop[~item] = TG_OPT_NO_ITEM;
}

// Renumbers the places so that each loop's blocks are together, a dominator still first.
TG_INTERNAL void tg__opt_group_loops(tgOpt *O) {
	i32 n = O->bc, ln = (i32)O->loops.count;
	if (ln == 0) return;
	i32 *next_block = tg_alloc_items(O->a, i32, n), *next_loop = tg_alloc_items(O->a, i32, ln);
	i32 first = TG_OPT_NO_ITEM, last = TG_OPT_NO_ITEM;
	for (i32 i = 0; i < n; i++) {
		i32 l = O->loop_of[i];
		if (l >= 0 && O->loops.data[l].head == i) {
			tg__opt_append_item(O, next_block, next_loop, &last, &first, O->loops.data[l].parent, ~l);
		}
		tg__opt_append_item(O, next_block, next_loop, &last, &first, l, i);
	}
	i32 *at = tg_alloc_items(O->a, i32, n), *seq = tg_alloc_items(O->a, i32, n); // old place -> new, and back
	i32 *open = tg_alloc_items(O->a, i32, ln);
	i32 depth = 0, k = 0;
	for (i32 item = first;;) {
		if (item == TG_OPT_NO_ITEM) {
			if (depth == 0) break;
			i32 l = open[--depth];
			O->loops.data[l].count = k - O->loops.data[l].count;
			item = next_loop[l];
		} else if (item >= 0) {
			seq[k] = item;
			at[item] = k++;
			item = next_block[item];
		} else {
			i32 l = ~item;
			O->loops.data[l].count = k; // where it starts, until it ends
			open[depth++] = l;
			item = O->loops.data[l].first;
		}
	}
	TG_ASSERT(k == n);
	tgBlock **b = tg_alloc_items(O->a, tgBlock *, n);
	i32 *idom = tg_alloc_items(O->a, i32, n), *tin = tg_alloc_items(O->a, i32, n);
	i32 *size = tg_alloc_items(O->a, i32, n), *loop_of = tg_alloc_items(O->a, i32, n);
	for (i32 i = 0; i < n; i++) {
		i32 o = seq[i];
		b[i] = O->b[o];
		O->pos[b[i]->index] = i;
		idom[i] = at[O->idom[o]];
		tin[i] = O->tin[o];
		size[i] = O->size[o];
		loop_of[i] = O->loop_of[o];
	}
	for (i32 l = 0; l < ln; l++) O->loops.data[l].head = at[O->loops.data[l].head];
	O->b = b;
	O->idom = idom;
	O->tin = tin;
	O->size = size;
	O->loop_of = loop_of;
	tg__opt_edges(O);
}

// The blocks that the entry reaches, in reverse postorder with each loop's together. Of two
// successors the one the builder placed first stays first. p->order is unchanged.
TG_INTERNAL void tg__opt_cfg(tgOpt *O) {
	tgProc *p = O->p;
	i32 n = (i32)p->order.count;
	O->pos = tg_alloc_items(O->a, i32, p->blocks.count);
	i32 *old = tg_alloc_items(O->a, i32, p->blocks.count);
	for (i32 i = 0; i < n; i++) old[p->order.data[i]->index] = i;
	u8 *step = tg_alloc_items(O->a, u8, n); // 0: not seen, else 1 + the successors visited
	i32 *stack = tg_alloc_items(O->a, i32, n), *post = tg_alloc_items(O->a, i32, n);
	i32 sp = 0, np = 0;
	stack[sp++] = 0;
	step[0] = 1;
	while (sp > 0) {
		i32 x = stack[sp-1];
		i32 t[2];
		i32 k = tg__opt_targets(p->order.data[x], t);
		if (step[x] > k) {
			post[np++] = x;
			sp--;
			continue;
		}
		if (k == 2 && old[t[0]] < old[t[1]]) {
			i32 u = t[0];
			t[0] = t[1];
			t[1] = u;
		}
		i32 y = old[t[step[x]++ - 1]];
		if (step[y]) continue;
		step[y] = 1;
		stack[sp++] = y;
	}
	memset(O->pos, 0xff, sizeof(i32) * (usize)p->blocks.count);
	O->bc = np;
	O->b = tg_alloc_items(O->a, tgBlock *, np);
	for (i32 i = 0; i < np; i++) {
		O->b[i] = p->order.data[post[np-1-i]];
		O->pos[O->b[i]->index] = i;
	}
	tg__opt_edges(O);
	tg__opt_dominators(O);
	tg__opt_loops(O);
	tg__opt_group_loops(O);
}

// Makes the graph's blocks and their order the procedure's.
TG_INTERNAL void tg__opt_commit(tgOpt *O) {
	tgProc *p = O->p;
	for (isize i = 0; i < p->order.count; i++) p->order.data[i]->placed = O->pos[p->order.data[i]->index] >= 0;
	p->order.count = O->bc;
	memcpy(p->order.data, O->b, sizeof(O->b[0]) * (usize)O->bc);
}

typedef struct tgOptVerify { tgOpt *O; i32 *def; i32 at; bool ok; } tgOptVerify;

TG_INTERNAL void tg__opt_verify_vreg(void *ctx, u32 v, bool is_def) {
	tgOptVerify *V = (tgOptVerify *)ctx;
	if (v == 0) return;
	if (is_def) {
		if (V->def[v] != 0) V->ok = false;
		V->def[v] = V->at + 1;
	} else if (V->def[v] == 0 || !tg__opt_dom(V->O, V->def[v] - 1, V->at)) {
		V->ok = false;
	}
}

// Whether each vreg has one definition, before and above all its reads.
TG_INTERNAL bool tg__opt_verify(tgOpt *O) {
	tgOptVerify V;
	V.O = O;
	V.def = tg_alloc_items(O->a, i32, O->p->vregs.count);
	V.ok = true;
	for (V.at = 0; V.at < O->bc && V.ok; V.at++) {
		tgInstrArray const *is = &O->b[V.at]->instrs;
		for (isize ii = 0; ii < is->count; ii++) tg_for_each_vreg(O->p, &is->data[ii], tg__opt_verify_vreg, &V);
	}
	return V.ok;
}

// Whether b only jumps on. With debug info a line of its own keeps a block.
TG_INTERNAL bool tg__opt_forwards(tgProc *p, tgBlock *b) {
	bool lines = tg_debug_info(p->m);
	for (isize ii = 0; ii < b->instrs.count; ii++) {
		tgInstr const *in = &b->instrs.data[ii];
		if (in->op == tgOp_Jump) return true;
		if (in->op == tgOp_Nop && in->imm == 0) continue;
		if (lines || (in->op != tgOp_Loc && in->op != tgOp_Scope)) return false;
	}
	return false;
}

TG_INTERNAL i32 tg__opt_thread(tgProc *p, i32 t) {
	for (i32 hops = 0; hops < 8; hops++) {
		tgBlock *b = p->blocks.data[t];
		if (b == p->order.data[0] || !tg__opt_forwards(p, b) || tg__opt_last(b)->imm == t) break;
		t = (i32)tg__opt_last(b)->imm;
	}
	return t;
}

// The scope in force at the end of instrs, which start in `scope`.
TG_INTERNAL i32 tg__opt_end_scope(tgInstrArray const *is, i32 scope) {
	for (isize ii = is->count-1; ii >= 0; ii--) if (is->data[ii].op == tgOp_Scope) return (i32)is->data[ii].imm;
	return scope;
}

// Jumps to a block that only jumps go to where it does, a branch with one target is a jump,
// a block that one jump alone reaches joins the block jumping to it, and what the entry does not
// reach goes. Returns whether it changed the graph.
TG_INTERNAL bool tg__opt_simplify_cfg(tgOpt *O) {
	tgProc *p = O->p;
	isize nb = p->blocks.count;
	bool changed = false;
	i32 *npred = tg_alloc_items(O->a, i32, nb);
	bool *jumped = tg_alloc_items(O->a, bool, nb), *seen = tg_alloc_items(O->a, bool, nb);
	tgI32Array work;
	tg_array_make_cap(O->a, &work, 0, p->order.count);
	i32 entry = p->order.data[0]->index;
	tg_array_add(&work, entry);
	seen[entry] = true;
	while (work.count > 0) {
		tgBlock *b = p->blocks.data[tg_array_pop(&work)];
		tgInstr *last = tg__opt_last(b);
		if (last->op == tgOp_Branch) {
			i32 x = tg__opt_thread(p, (i32)last->imm), y = tg__opt_thread(p, (i32)last->c);
			i64 k = 0;
			changed = changed || x != (i32)last->imm || y != (i32)last->c;
			last->imm = x;
			last->c = (u32)y;
			if (tg_known(p, last->a, &k)) x = y = (k & 0xff) != 0 ? x : y;
			if (x == y) {
				tg__opt_set_jump(last, x);
				changed = true;
			}
		} else if (last->op == tgOp_Jump) {
			i32 x = tg__opt_thread(p, (i32)last->imm);
			changed = changed || x != (i32)last->imm;
			last->imm = x;
		}
		i32 t[2];
		i32 n = tg__opt_targets(b, t);
		for (i32 k = 0; k < n; k++) {
			npred[t[k]]++;
			if (n == 1) jumped[t[k]] = true;
			if (seen[t[k]]) continue;
			seen[t[k]] = true;
			tg_array_add(&work, t[k]);
		}
	}
	isize kept = 0;
	for (isize i = 0; i < p->order.count; i++) {
		tgBlock *b = p->order.data[i];
		bool joins = b->index != entry && npred[b->index] == 1 && jumped[b->index];
		if (!seen[b->index]) {
			b->placed = false;
			continue;
		}
		if (joins) continue;
		i32 scope = -1;
		while (tg__opt_last(b)->op == tgOp_Jump) {
			i32 ti = (i32)tg__opt_last(b)->imm;
			if (ti == entry || npred[ti] != 1 || ti == b->index) break;
			tgBlock *t = p->blocks.data[ti];
			if (scope < 0) scope = tg__opt_end_scope(&b->instrs, b->debug_scope);
			b->instrs.count--;
			if (t->debug_scope != scope) {
				tgInstr s = tg_instr(tgOp_Scope);
				s.imm = t->debug_scope;
				tg_array_add(&b->instrs, s);
			}
			tg_array_add_elems(&b->instrs, t->instrs.data, t->instrs.count);
			scope = tg__opt_end_scope(&t->instrs, t->debug_scope);
			t->placed = false;
			changed = true;
		}
	}
	for (isize i = 0; i < p->order.count; i++) {
		if (p->order.data[i]->placed) p->order.data[kept++] = p->order.data[i];
	}
	changed = changed || kept != p->order.count;
	p->order.count = kept;
	return changed;
}

////////////////////////////////////////////////////////////////
// The locals
////////////////////////////////////////////////////////////////

TG_INTERNAL void tg__opt_lea_use(void *ctx, u32 v, bool is_def) {
	tgOpt *O = (tgOpt *)ctx;
	if (!is_def && O->lea.data[v] != 0) O->leas.data[O->lea.data[v]-1].uses++;
}

// The local or incoming memory that v is the address of.
TG_INTERNAL bool tg__opt_address(tgOpt const *O, u32 v, tgMem *m) {
	if ((isize)v >= O->lea.count || O->lea.data[v] == 0) return false; // the later passes make new vregs
	*m = O->leas.data[O->lea.data[v]-1].mem;
	return true;
}

// The local that v points into, or -1.
TG_INTERNAL i32 tg__opt_points_to(tgOpt const *O, u32 v) {
	tgMem m;
	return tg__opt_address(O, v, &m) && m.kind == tgMem_Local ? (i32)m.base : -1;
}

// An access through a local's address names the local.
TG_INTERNAL void tg__opt_fold_mem(tgOpt const *O, tgMem *m) {
	tgMem l;
	if (m->kind != tgMem_Reg || !tg__opt_address(O, m->base, &l)) return;
	i64 off = (i64)l.offset + m->offset;
	if (off < -(1ll << 30) || off > (1ll << 30)) return;
	m->kind = l.kind;
	m->base = l.base;
	m->offset = (i32)off;
}

// What the passes need of the locals. Accesses through a lea of a local become direct on the way.
TG_INTERNAL void tg__opt_scan_locals(tgOpt *O) {
	tgProc *p = O->p;
	isize ln = p->locals.count;
	O->esc  = tg_alloc_items(O->a, bool, ln);
	O->dbg  = tg_alloc_items(O->a, bool, ln);
	O->nwr  = tg_alloc_items(O->a, i32, ln);
	O->nref = tg_alloc_items(O->a, i32, ln);
	tg_array_make(O->a, &O->lea, p->vregs.count);
	tg_array_make(O->a, &O->leas, 0);
	if (ln == 0) return;
	for (isize i = 0; i < p->debug_vars.count; i++) {
		if (p->debug_vars.data[i].local >= 0) O->dbg[p->debug_vars.data[i].local] = true;
	}
	for (isize i = 0; i < p->params_in.count; i++) {
		tgMem const *d = &p->params_in.data[i].dst;
		if (d->kind != tgMem_Local) continue;
		O->nwr[d->base]++;
		O->nref[d->base]++;
	}
	for (i32 bi = 0; bi < O->bc; bi++) {
		tgInstrArray *is = &O->b[bi]->instrs;
		for (isize ii = 0; ii < is->count; ii++) {
			tgInstr *in = &is->data[ii];
			switch (in->op) {
			case tgOp_Nop:
			case tgOp_Loc:
			case tgOp_Scope:
			case tgOp_IConst:
			case tgOp_FConst:
			case tgOp_Jump:
				continue;
			case tgOp_Load:
			case tgOp_Store:
			case tgOp_MemZero:
			case tgOp_Lea:
				tg__opt_fold_mem(O, &in->mem);
				break;
			case tgOp_MemCopy:
			case tgOp_MemMove:
				if (O->lea.data[in->a]) O->leas.data[O->lea.data[in->a]-1].copies++;
				if (O->lea.data[in->b]) O->leas.data[O->lea.data[in->b]-1].copies++;
				if (tg__opt_points_to(O, in->a) >= 0) O->nwr[tg__opt_points_to(O, in->a)]++;
				break;
			case tgOp_Call:
			case tgOp_Ret:
			case tgOp_Syscall: {
				tgCall *c = &p->calls.data[(isize)in->imm];
				for (isize i = 0; i < c->args.count; i++) {
					if (!tg__opt_arg_in_mem(&c->args.data[i])) continue;
					tgMem *m = &c->args.data[i].mem;
					tg__opt_fold_mem(O, m);
					if (m->kind == tgMem_Local) O->nref[m->base]++;
				}
				for (isize i = 0; i < c->rets.count; i++) {
					tgMem *m = &c->rets.data[i].dst;
					tg__opt_fold_mem(O, m);
					if (m->kind != tgMem_Local) continue;
					O->nref[m->base]++;
					O->nwr[m->base]++;
				}
				break;
			}
			}
			tg_for_each_vreg(p, in, tg__opt_lea_use, O);
			if (in->op == tgOp_Lea) {
				if (in->mem.kind != tgMem_Incoming && (in->mem.kind != tgMem_Local || p->locals.data[in->mem.base].over_align > 16)) {
					if (in->mem.kind == tgMem_Local) O->esc[in->mem.base] = true;
					continue;
				}
				tgOptLea l;
				l.mem = in->mem;
				l.uses = l.copies = 0;
				tg_array_add(&O->leas, l);
				O->lea.data[in->dst] = (i32)O->leas.count;
				continue;
			}
			if (in->mem.kind != tgMem_Local) continue;
			u32 l = in->mem.base;
			O->nref[l]++;
			if (in->op == tgOp_Store || in->op == tgOp_MemZero) O->nwr[l]++;
			else if (in->op != tgOp_Load) O->esc[l] = true;
			if (in->flags & tgInstrFlag_Volatile) O->esc[l] = true;
		}
	}
	for (isize i = 0; i < O->leas.count; i++) {
		tgOptLea const *l = &O->leas.data[i];
		if (l->mem.kind != tgMem_Local) continue;
		O->nref[l->mem.base] += l->uses;
		if (l->uses != l->copies) O->esc[l->mem.base] = true;
	}
}

////////////////////////////////////////////////////////////////
// Small aggregates
////////////////////////////////////////////////////////////////

// A local of up to 32 bytes that only plain accesses to its fields and whole moves touch becomes
// one local per field, which the register allocator can keep in registers. Its copies become
// loads and stores of the fields.

typedef struct tgOptSlot { u8 off; tgType type; u32 local; } tgOptSlot;

typedef struct tgOptAgg {
	u32       l;
	bool      ok;
	i32       n;
	u64       used; // the bytes in a slot
	tgOptSlot s[TG_OPT_AGG_SLOTS];
} tgOptAgg;
TG_ARRAY(tgOptAggArray, tgOptAgg);

typedef u8 tgOptAccessKind;
enum {
	tgOptAccess_Field, // a load or store of `type`
	tgOptAccess_Piece, // a register's part of a call, result or parameter: `size` bytes of any type
	tgOptAccess_Words, // a copy on the stack, passed as 8 byte words
	tgOptAccess_Range, // zeroed
	tgOptAccess_Copy,  // from `agg` (-1: other memory) at off to `to` at to_off
};

typedef struct tgOptAccess {
	tgOptAccessKind kind;
	tgType          type;
	i32             agg, to;
	i64             off, to_off, size;
} tgOptAccess;
TG_ARRAY(tgOptAccessArray, tgOptAccess);

typedef struct tgOptSroa {
	tgOpt *          O;
	i32 *            of; // local -> 1 + its tgOptAgg, or 0
	tgOptAggArray    aggs;
	tgOptAccessArray acc;
	// the graph of the copies, by their number in the order of `acc`
	i32              copy_count;
	i32 *            copies;     // its place in acc
	i32 *            copy_start; // per tgOptAgg, where its copies start in copy_of; one more ends it
	i32 *            copy_of;
	i64 *            queue;      // tg__opt_share_slots: a heap of sweep << 32 | copy
	i32 *            queued;     // per copy, the last sweep it was put in
} tgOptSroa;

TG_INTERNAL u64 tg__opt_bytes(i64 off, i64 size) { return ((1ull << size) - 1) << off; }

TG_INTERNAL tgOptSlot *tg__opt_slot(tgOptAgg *g, i64 off, i64 size) {
	for (i32 i = 0; i < g->n; i++) if (g->s[i].off == off && tg_type_size(g->s[i].type) == size) return &g->s[i];
	return NULL;
}

// A slot for `type` at off. With `any` one of its size and any type will do.
TG_INTERNAL bool tg__opt_add_slot(tgOpt *O, tgOptAgg *g, i64 off, tgType type, bool any) {
	i64 size = tg_type_size(type);
	if (type == tgType_None || type == tgType_V128 || off < 0 || off % size != 0 || off + size > O->p->locals.data[g->l].size) return false;
	tgOptSlot *s = tg__opt_slot(g, off, size);
	if (s != NULL) return any || s->type == type;
	if ((g->used & tg__opt_bytes(off, size)) != 0 || g->n == TG_OPT_AGG_SLOTS) return false;
	g->used |= tg__opt_bytes(off, size);
	g->s[g->n].off = (u8)off;
	g->s[g->n].type = type;
	g->n++;
	return true;
}

TG_INTERNAL tgType tg__opt_int_of(i64 size) {
	return size == 1 ? tgType_I8 : size == 2 ? tgType_I16 : size == 4 ? tgType_I32 : size == 8 ? tgType_I64 : tgType_None;
}

// Whether no slot lies partly in [off, off + size).
TG_INTERNAL bool tg__opt_range_ok(tgOpt *O, tgOptAgg const *g, i64 off, i64 size) {
	if (off < 0 || size <= 0 || off + size > O->p->locals.data[g->l].size) return false;
	u64 r = tg__opt_bytes(off, size);
	for (i32 i = 0; i < g->n; i++) {
		u64 s = tg__opt_bytes(g->s[i].off, tg_type_size(g->s[i].type));
		if ((s & r) != 0 && (s & r) != s) return false;
	}
	return true;
}

// Slots for the bytes of [off, off + size) without one.
TG_INTERNAL bool tg__opt_fill(tgOpt *O, tgOptAgg *g, i64 off, i64 size, i64 max) {
	for (i64 at = off; at < off + size; ) {
		if (g->used & (1ull << at)) {
			at++;
			continue;
		}
		i64 n = max;
		while (n > 1 && (at % n != 0 || at + n > off + size || (g->used & tg__opt_bytes(at, n)) != 0)) n /= 2;
		if (!tg__opt_add_slot(O, g, at, tg__opt_int_of(n), true)) return false;
		at += n;
	}
	return true;
}

TG_INTERNAL tgOptAgg *tg__opt_agg(tgOptSroa *S, i32 g) {
	return g >= 0 && S->aggs.data[g].ok ? &S->aggs.data[g] : NULL;
}

TG_INTERNAL void tg__opt_reject(tgOptAgg *g, bool *again) {
	g->ok = false;
	*again = true;
}

// Numbers the copies, and lists those of each aggregate.
TG_INTERNAL void tg__opt_link_copies(tgOptSroa *S) {
	tgArena *a = S->O->a;
	i32 n = 0;
	for (isize i = 0; i < S->acc.count; i++) n += S->acc.data[i].kind == tgOptAccess_Copy;
	S->copy_count = n;
	S->copies = tg_alloc_items(a, i32, n);
	S->copy_start = tg_alloc_items(a, i32, S->aggs.count + 2);
	S->copy_of = tg_alloc_items(a, i32, 2*(isize)n);
	S->queue = tg_alloc_items(a, i64, n);
	S->queued = tg_alloc_items(a, i32, n);
	n = 0;
	for (isize i = 0; i < S->acc.count; i++) {
		tgOptAccess const *c = &S->acc.data[i];
		if (c->kind != tgOptAccess_Copy) continue;
		S->copies[n++] = (i32)i;
		if (c->agg >= 0) S->copy_start[c->agg+2]++;
		if (c->to >= 0) S->copy_start[c->to+2]++;
	}
	for (isize g = 0; g < S->aggs.count; g++) S->copy_start[g+2] += S->copy_start[g+1];
	for (i32 k = 0; k < n; k++) {
		tgOptAccess const *c = &S->acc.data[S->copies[k]];
		if (c->agg >= 0) S->copy_of[S->copy_start[c->agg+1]++] = k;
		if (c->to >= 0) S->copy_of[S->copy_start[c->to+1]++] = k;
	}
}

TG_INTERNAL void tg__opt_queue_push(i64 *q, i32 *n, i64 x) {
	i32 i = (*n)++;
	for (; i > 0 && q[(i-1)/2] > x; i = (i-1)/2) q[i] = q[(i-1)/2];
	q[i] = x;
}

TG_INTERNAL i64 tg__opt_queue_pop(i64 *q, i32 *n) {
	i64 top = q[0], x = q[--(*n)];
	i32 i = 0;
	for (i32 k = 1; k < *n; k = 2*i + 1) {
		if (k + 1 < *n && q[k+1] < q[k]) k++;
		if (q[k] >= x) break;
		q[i] = q[k];
		i = k;
	}
	q[i] = x;
	return top;
}

// Gives both sides of each copy the same slots, until nothing changes. Which locals a conflict
// rejects depends on the order, so the copies go in sweeps over `acc`. A sweep after the first
// visits only the copies of an aggregate that changed; at the others there is nothing to do.
TG_INTERNAL void tg__opt_share_slots(tgOptSroa *S, bool *again) {
	i32 n = S->copy_count; // a copy is queued once at a time
	for (i32 i = 0; i < n; i++) {
		S->queue[i] = i;
		S->queued[i] = 0;
	}
	while (n > 0) {
		i64 next = tg__opt_queue_pop(S->queue, &n);
		i32 sweep = (i32)(next >> 32), at_copy = (i32)(next & 0x7fffffff);
		tgOptAccess const *c = &S->acc.data[S->copies[at_copy]];
		tgOptAgg *f = tg__opt_agg(S, c->agg), *t = tg__opt_agg(S, c->to);
		if (f != NULL && !tg__opt_range_ok(S->O, f, c->off, c->size)) { tg__opt_reject(f, again); f = NULL; }
		if (t != NULL && !tg__opt_range_ok(S->O, t, c->to_off, c->size)) { tg__opt_reject(t, again); t = NULL; }
		if (f == NULL || t == NULL) continue;
		i32 fn = f->n, tn = t->n;
		bool ok = true;
		for (i32 k = 0; k < f->n && ok; k++) {
			i64 at = f->s[k].off;
			if (at >= c->off && at < c->off + c->size) ok = tg__opt_add_slot(S->O, t, at - c->off + c->to_off, f->s[k].type, false);
		}
		for (i32 k = 0; k < t->n && ok; k++) {
			i64 at = t->s[k].off;
			if (at >= c->to_off && at < c->to_off + c->size) ok = tg__opt_add_slot(S->O, f, at - c->to_off + c->off, t->s[k].type, false);
		}
		if (!ok) {
			tg__opt_reject(f, again);
			tg__opt_reject(t, again);
			continue;
		}
		for (i32 side = 0; side < 2; side++) {
			i32 g = side == 0 ? c->agg : c->to;
			if (side == 0 ? f->n == fn : t->n == tn) continue;
			for (i32 k = S->copy_start[g]; k < S->copy_start[g+1]; k++) {
				i32 x = S->copy_of[k];
				i32 when = x > at_copy ? sweep : sweep + 1;
				if (S->queued[x] >= when) continue;
				S->queued[x] = when;
				tg__opt_queue_push(S->queue, &n, (i64)when << 32 | x);
			}
		}
	}
}

// Decides the slots. A local whose accesses do not fit any drops out, and the others start over,
// since a copy from or to it is one from or to other memory now.
TG_INTERNAL bool tg__opt_decide_slots(tgOptSroa *S) {
	tgOpt *O = S->O;
	bool again = true;
	tg__opt_link_copies(S);
	for (i32 round = 0; again; round++) {
		again = false;
		bool any = false;
		for (isize i = 0; i < S->aggs.count; i++) {
			if (round == 8) S->aggs.data[i].ok = false;
			S->aggs.data[i].n = 0;
			S->aggs.data[i].used = 0;
			any = any || S->aggs.data[i].ok;
		}
		if (!any) return false;
		// the types of the fields first, then the bytes that only calls name, then the rest
		for (i32 pass = 0; pass < 3; pass++) {
			for (isize i = 0; i < S->acc.count; i++) {
				tgOptAccess const *c = &S->acc.data[i];
				tgOptAgg *g = tg__opt_agg(S, c->agg);
				if (g == NULL) continue;
				bool ok = true;
				if (pass == 0 && c->kind == tgOptAccess_Field) ok = tg__opt_add_slot(O, g, c->off, c->type, false);
				if (pass == 1 && c->kind == tgOptAccess_Piece) ok = tg__opt_add_slot(O, g, c->off, c->type, true);
				if (pass == 1 && c->kind == tgOptAccess_Words) {
					ok = c->off % 8 == 0 && c->size % 8 == 0 && tg__opt_range_ok(O, g, c->off, c->size) && tg__opt_fill(O, g, c->off, c->size, 8);
					for (i64 at = 0; at < c->size && ok; at += 8) ok = tg__opt_slot(g, c->off + at, 8) != NULL;
				}
				if (pass == 2 && c->kind == tgOptAccess_Copy && tg__opt_agg(S, c->to) == NULL) {
					ok = tg__opt_range_ok(O, g, c->off, c->size) && tg__opt_fill(O, g, c->off, c->size, 8);
				}
				if (!ok) tg__opt_reject(g, &again);
			}
			tg__opt_share_slots(S, &again);
		}
		// a slot added late may cut an access checked early
		for (isize i = 0; i < S->acc.count; i++) {
			tgOptAccess const *c = &S->acc.data[i];
			tgOptAgg *g = tg__opt_agg(S, c->agg);
			if (g == NULL) continue;
			bool ok = tg__opt_range_ok(O, g, c->off, c->size);
			if (c->kind == tgOptAccess_Piece) ok = ok && tg__opt_slot(g, c->off, c->size) != NULL;
			if (c->kind == tgOptAccess_Words) {
				for (i64 at = 0; at < c->size && ok; at += 8) ok = tg__opt_slot(g, c->off + at, 8) != NULL;
			}
			// every byte that leaves for other memory has a slot
			if (c->kind == tgOptAccess_Copy && tg__opt_agg(S, c->to) == NULL) {
				ok = ok && (~g->used & tg__opt_bytes(c->off, c->size)) == 0;
			}
			if (!ok) tg__opt_reject(g, &again);
		}
	}
	return true;
}

TG_INTERNAL void tg__opt_note_access(tgOptSroa *S, tgOptAccessKind kind, tgMem const *m, tgType type, i64 size) {
	if (m->kind != tgMem_Local || S->of[m->base] == 0) return;
	tgOptAccess c;
	memset(&c, 0, sizeof(c));
	c.kind = kind;
	c.type = type;
	c.agg = S->of[m->base] - 1;
	c.to = -1;
	c.off = m->offset;
	c.size = size;
	tg_array_add(&S->acc, c);
}

TG_INTERNAL bool tg__opt_arg_is_words(tgCallArg const *arg) {
	return arg->kind == tgCallArg_StackMem && (arg->type == tgType_None || arg->size > 8) && arg->type != tgType_V128;
}

TG_INTERNAL void tg__opt_gather(tgOptSroa *S) {
	tgOpt *O = S->O;
	tgProc *p = O->p;
	for (isize i = 0; i < p->params_in.count; i++) {
		tgParamIn const *in = &p->params_in.data[i];
		bool fp = in->loc == tgLoc_Xmm || tg_type_is_float(in->type);
		tgType t = in->type == tgType_V128 ? tgType_None : !fp ? tg__opt_int_of(in->size) : in->size == 4 ? tgType_F32 : in->size == 8 ? tgType_F64 : tgType_None;
		tg__opt_note_access(S, tgOptAccess_Piece, &in->dst, t, in->size);
	}
	for (i32 bi = 0; bi < O->bc; bi++) {
		tgInstrArray const *is = &O->b[bi]->instrs;
		for (isize ii = 0; ii < is->count; ii++) {
			tgInstr const *in = &is->data[ii];
			switch (in->op) {
			case tgOp_Load:
			case tgOp_Store:
				tg__opt_note_access(S, tgOptAccess_Field, &in->mem, in->type, tg_type_size(in->type));
				break;
			case tgOp_MemZero:
				tg__opt_note_access(S, tgOptAccess_Range, &in->mem, tgType_None, in->imm);
				break;
			case tgOp_MemCopy:
			case tgOp_MemMove: {
				tgMem f, t;
				bool kf = tg__opt_address(O, in->b, &f), kt = tg__opt_address(O, in->a, &t);
				tgOptAccess c;
				memset(&c, 0, sizeof(c));
				c.kind = tgOptAccess_Copy;
				c.agg = kf && f.kind == tgMem_Local ? S->of[f.base] - 1 : -1;
				c.to  = kt && t.kind == tgMem_Local ? S->of[t.base] - 1 : -1;
				if (c.agg < 0 && c.to < 0) break;
				c.off = c.agg >= 0 ? f.offset : 0;
				c.to_off = c.to >= 0 ? t.offset : 0;
				c.size = in->imm;
				tg_array_add(&S->acc, c);
				break;
			}
			case tgOp_Call:
			case tgOp_Ret:
			case tgOp_Syscall: {
				tgCall const *c = &p->calls.data[(isize)in->imm];
				for (isize i = 0; i < c->args.count; i++) {
					tgCallArg const *arg = &c->args.data[i];
					if (!tg__opt_arg_in_mem(arg)) continue;
					tgType t = arg->kind == tgCallArg_X87Mem || arg->type == tgType_V128 ? tgType_None :
					           arg->kind != tgCallArg_XmmMem ? tg__opt_int_of(arg->size) :
					           arg->size == 4 ? tgType_F32 : arg->size == 8 ? tgType_F64 : tgType_None;
					tg__opt_note_access(S, tg__opt_arg_is_words(arg) ? tgOptAccess_Words : tgOptAccess_Piece, &arg->mem, t, arg->size);
				}
				for (isize i = 0; i < c->rets.count; i++) {
					tgCallRet const *r = &c->rets.data[i];
					tgType t = r->loc == tgLoc_Gpr ? tg__opt_int_of(r->size) :
					           r->loc != tgLoc_Xmm ? tgType_None : r->size == 4 ? tgType_F32 : r->size == 8 ? tgType_F64 : tgType_None;
					tg__opt_note_access(S, tgOptAccess_Piece, &r->dst, t, r->size);
				}
				break;
			}
			}
		}
	}
}

TG_INTERNAL tgOptAgg *tg__opt_agg_of(tgOptSroa *S, tgMem const *m) {
	return m->kind == tgMem_Local && (isize)m->base < S->O->p->locals.count ? tg__opt_agg(S, S->of[m->base] - 1) : NULL;
}

// The field's own local, when m is `size` bytes of a split local. Its type goes to `type`, unless NULL.
TG_INTERNAL bool tg__opt_redirect(tgOptSroa *S, tgMem *m, i64 size, tgType *type) {
	tgOptAgg *g = tg__opt_agg_of(S, m);
	if (g == NULL) return false;
	tgOptSlot const *s = tg__opt_slot(g, m->offset, size);
	TG_ASSERT(s != NULL);
	*m = tg_mem(tgMem_Local, s->local, 0);
	if (type != NULL) *type = s->type;
	return true;
}

TG_INTERNAL u32 tg__opt_emit_load(tgOpt *O, tgType t, tgMem m) {
	tgInstr in = tg_instr_t(tgOp_Load, t);
	in.dst = tg_new_vreg(O->p, t);
	in.mem = m;
	tg_array_add(&O->out, in);
	return in.dst;
}

TG_INTERNAL void tg__opt_emit_store(tgOpt *O, tgType t, tgMem m, u32 v) {
	tgInstr in = tg_instr_t(tgOp_Store, t);
	in.a = v;
	in.mem = m;
	tg_array_add(&O->out, in);
}

// All loads before the first store, so the two sides may overlap.
TG_INTERNAL void tg__opt_split_copy(tgOptSroa *S, tgInstr const *in) {
	tgOpt *O = S->O;
	tgMem f, t;
	if (!tg__opt_address(O, in->b, &f)) f = tg_mem(tgMem_Reg, in->b, 0);
	if (!tg__opt_address(O, in->a, &t)) t = tg_mem(tgMem_Reg, in->a, 0);
	tgOptAgg *fg = tg__opt_agg_of(S, &f), *tg = tg__opt_agg_of(S, &t);
	tgOptAgg const *by = fg != NULL ? fg : tg;
	i64 base = fg != NULL ? f.offset : t.offset;
	u32 v[TG_OPT_AGG_SLOTS];
	for (i32 pass = 0; pass < 2; pass++) {
		for (i32 i = 0; i < by->n; i++) {
			tgOptSlot const *s = &by->s[i];
			i64 at = s->off - base;
			if (at < 0 || at >= in->imm) continue;
			tgMem m = tg_mem_offset(pass == 0 ? f : t, at);
			m.align = 0;
			tg__opt_redirect(S, &m, tg_type_size(s->type), NULL);
			if (pass == 0) v[i] = tg__opt_emit_load(O, s->type, m);
			else tg__opt_emit_store(O, s->type, m, v[i]);
		}
	}
}

TG_INTERNAL void tg__opt_split_call(tgOptSroa *S, tgCall *c) {
	tgOpt *O = S->O;
	isize extra = 0;
	for (isize i = 0; i < c->args.count; i++) {
		tgCallArg *arg = &c->args.data[i];
		if (!tg__opt_arg_in_mem(arg) || tg__opt_agg_of(S, &arg->mem) == NULL) continue;
		if (tg__opt_arg_is_words(arg)) {
			extra += arg->size/8 - 1;
			continue;
		}
		tgType t = tgType_None;
		tg__opt_redirect(S, &arg->mem, arg->size, &t);
		// a float argument goes in by its value: the local then never needs memory
		if (arg->kind == tgCallArg_XmmMem && tg_type_is_float(t)) {
			arg->vreg = tg__opt_emit_load(O, t, arg->mem);
			arg->kind = tgCallArg_Xmm;
			arg->type = t;
			arg->ext = tgExt_None;
		}
	}
	for (isize i = 0; i < c->rets.count; i++) tg__opt_redirect(S, &c->rets.data[i].dst, c->rets.data[i].size, NULL);
	bool words = false;
	for (isize i = 0; i < c->args.count && !words; i++) words = tg__opt_arg_is_words(&c->args.data[i]) && tg__opt_agg_of(S, &c->args.data[i].mem) != NULL;
	if (!words) return;
	tgCallArg *args = tg_alloc_items(O->a, tgCallArg, c->args.count + extra);
	isize n = 0;
	for (isize i = 0; i < c->args.count; i++) {
		tgCallArg const *arg = &c->args.data[i];
		tgOptAgg *g = tg__opt_arg_is_words(arg) ? tg__opt_agg_of(S, &arg->mem) : NULL;
		if (g == NULL) {
			args[n++] = *arg;
			continue;
		}
		for (i32 at = 0; at < arg->size; at += 8) {
			tgOptSlot const *s = tg__opt_slot(g, arg->mem.offset + at, 8);
			tgCallArg w;
			memset(&w, 0, sizeof(w));
			w.kind = tgCallArg_Stack;
			w.type = s->type;
			w.size = 8;
			w.stack_offset = arg->stack_offset + at;
			w.vreg = tg__opt_emit_load(O, s->type, tg_mem(tgMem_Local, s->local, 0));
			args[n++] = w;
		}
	}
	c->args.data = args;
	c->args.count = n;
}

TG_INTERNAL bool tg__opt_split_aggregates(tgOpt *O) {
	tgProc *p = O->p;
	isize ln = p->locals.count;
	tgOptSroa S;
	memset(&S, 0, sizeof(S));
	S.O = O;
	S.aggs.arena = S.acc.arena = O->a;
	for (isize l = 0; l < ln; l++) {
		tgLocal const *x = &p->locals.data[l];
		if (x->size < 2 || x->size > TG_OPT_AGG_SIZE || x->over_align > 16 || x->aliasing || O->esc[l] || O->dbg[l] || O->nref[l] == 0) continue;
		if (S.of == NULL) S.of = tg_alloc_items(O->a, i32, ln);
		tgOptAgg g;
		memset(&g, 0, sizeof(g));
		g.l = (u32)l;
		g.ok = true;
		tg_array_add(&S.aggs, g);
		S.of[l] = (i32)S.aggs.count;
	}
	if (S.aggs.count == 0) return false;
	tg__opt_gather(&S);
	// a scalar that only whole accesses touch is one field already
	bool *split = tg_alloc_items(O->a, bool, S.aggs.count);
	bool any = false;
	for (isize i = 0; i < S.acc.count; i++) {
		tgOptAccess const *c = &S.acc.data[i];
		for (i32 k = 0; k < 2; k++) {
			i32 g = k == 0 ? c->agg : c->to;
			if (g < 0 || (c->kind <= tgOptAccess_Piece && c->size == p->locals.data[S.aggs.data[g].l].size)) continue;
			split[g] = true;
			any = true;
		}
	}
	if (!any) return false;
	for (isize i = 0; i < S.aggs.count; i++) S.aggs.data[i].ok = split[i];
	if (!tg__opt_decide_slots(&S)) return false;

	for (isize i = 0; i < S.aggs.count; i++) {
		tgOptAgg *g = &S.aggs.data[i];
		for (i32 k = 0; k < g->n && g->ok; k++) {
			i64 size = tg_type_size(g->s[k].type);
			g->s[k].local = (u32)tg_add_local_raw(p, size, size);
		}
	}
	// S.of covers the locals there were; the new ones are never split
	i32 *of = tg_alloc_items(O->a, i32, p->locals.count);
	memcpy(of, S.of, sizeof(i32) * (usize)ln);
	S.of = of;
	for (isize i = 0; i < p->params_in.count; i++) tg__opt_redirect(&S, &p->params_in.data[i].dst, p->params_in.data[i].size, NULL);
	for (i32 bi = 0; bi < O->bc; bi++) {
		tgBlock *b = O->b[bi];
		O->out.count = 0;
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgInstr in = b->instrs.data[ii];
			switch (in.op) {
			case tgOp_Load:
			case tgOp_Store:
				tg__opt_redirect(&S, &in.mem, tg_type_size(in.type), NULL);
				break;
			case tgOp_Lea:
				if (tg__opt_agg_of(&S, &in.mem) != NULL) continue; // only copies read it
				break;
			case tgOp_MemZero: {
				tgOptAgg const *g = tg__opt_agg_of(&S, &in.mem);
				if (g == NULL) break;
				for (i32 k = 0; k < g->n; k++) {
					tgOptSlot const *s = &g->s[k];
					if (s->off < in.mem.offset || s->off >= in.mem.offset + in.imm) continue;
					bool fp = tg_type_is_float(s->type);
					tgInstr z = tg_instr_t(fp ? tgOp_FConst : tgOp_IConst, s->type);
					z.dst = tg_new_vreg(p, s->type);
					if (!fp) {
						p->vinfo.data[z.dst].is_k = true;
						p->vinfo.data[z.dst].k = 0;
					}
					tg_array_add(&O->out, z);
					tg__opt_emit_store(O, s->type, tg_mem(tgMem_Local, s->local, 0), z.dst);
				}
				continue;
			}
			case tgOp_MemCopy:
			case tgOp_MemMove: {
				i32 f = tg__opt_points_to(O, in.b), t = tg__opt_points_to(O, in.a);
				if ((f < 0 || tg__opt_agg(&S, S.of[f] - 1) == NULL) && (t < 0 || tg__opt_agg(&S, S.of[t] - 1) == NULL)) break;
				tg__opt_split_copy(&S, &in);
				continue;
			}
			case tgOp_Call:
			case tgOp_Ret:
			case tgOp_Syscall:
				tg__opt_split_call(&S, &p->calls.data[(isize)in.imm]);
				break;
			}
			tg_array_add(&O->out, in);
		}
		tg__opt_set_instrs(b, &O->out);
	}
	return true;
}

////////////////////////////////////////////////////////////////
// Copies built in place
////////////////////////////////////////////////////////////////

// A temporary that is filled in one block and then copied whole to its destination is filled
// there right away: a struct built field by field, or a call's result.

typedef struct tgOptPlace {
	tgOpt *O;
	i32    tmp;
	i64    size;
	tgMem  dst;
	bool   dst_local; // a local that only instructions naming it reach, else memory
} tgOptPlace;

// The writes of the temporary by `in`, or -1 when it does something else with it, or with memory
// the destination may share.
TG_INTERNAL i32 tg__opt_place_step(tgOptPlace const *P, tgInstr const *in, bool *call) {
	tgOpt *O = P->O;
	tgProc *p = O->p;
	i32 d = P->dst_local ? (i32)P->dst.base : -1;
	*call = false;
	switch (in->op) {
	case tgOp_Load:
	case tgOp_Store:
	case tgOp_MemZero: {
		if (in->flags & tgInstrFlag_Volatile) return -1;
		if (in->mem.kind != tgMem_Local || O->esc[in->mem.base]) {
			if (in->mem.kind == tgMem_Local && (i32)in->mem.base == P->tmp) return -1;
			return P->dst_local ? 0 : -1;
		}
		if ((i32)in->mem.base == d) return -1;
		if ((i32)in->mem.base != P->tmp) return 0;
		i64 n = in->op == tgOp_MemZero ? in->imm : tg_type_size(in->type);
		return in->op != tgOp_Load && in->mem.offset >= 0 && in->mem.offset + n <= P->size ? 1 : -1;
	}
	case tgOp_Lea:
	case tgOp_Nop:
	case tgOp_Loc:
	case tgOp_Scope:
		return 0;
	case tgOp_MemCopy:
	case tgOp_MemMove: {
		i32 f = tg__opt_points_to(O, in->b), t = tg__opt_points_to(O, in->a);
		if (!P->dst_local || f == P->tmp || t == P->tmp || f == d || t == d) return -1;
		return 0;
	}
	case tgOp_Call: {
		if (!P->dst_local) return -1;
		tgCall const *c = &p->calls.data[(isize)in->imm];
		i32 n = 0;
		for (isize i = 0; i < c->args.count; i++) {
			tgCallArg const *arg = &c->args.data[i];
			if (tg__opt_arg_in_mem(arg)) {
				if (arg->mem.kind == tgMem_Local && (i32)arg->mem.base == P->tmp) return -1;
				// the call reads its arguments before it writes its result
				if (arg->mem.kind == tgMem_Local && (i32)arg->mem.base == d) *call = true;
				continue;
			}
			i32 l = tg__opt_points_to(O, arg->vreg);
			if (l == d) return -1;
			if (l != P->tmp) continue;
			tgMem m;
			if (!tg__opt_address(O, arg->vreg, &m) || n > 0 || c->sret_local != P->tmp + 1 || m.offset != 0 || O->leas.data[O->lea.data[arg->vreg]-1].uses != 1) return -1;
			n = 1;
		}
		if (c->target_vreg != 0 && tg__opt_points_to(O, c->target_vreg) >= 0) return -1;
		for (isize i = 0; i < c->rets.count; i++) {
			tgMem const *m = &c->rets.data[i].dst;
			if (m->kind == tgMem_Reg) {
				if (tg__opt_points_to(O, m->base) == P->tmp) return -1;
				continue;
			}
			if (m->kind != tgMem_Local) continue;
			if ((i32)m->base == d) return -1;
			if ((i32)m->base != P->tmp) continue;
			if (m->offset < 0 || m->offset + c->rets.data[i].size > P->size) return -1;
			n++;
		}
		return n;
	}
	}
	if (in->mem.kind == tgMem_Local && ((i32)in->mem.base == P->tmp || (i32)in->mem.base == d)) return -1;
	return tg_op_is_pure(in->op) ? 0 : -1;
}

TG_INTERNAL void tg__opt_place_mem(tgOptPlace const *P, tgMem *m) {
	if (m->kind == tgMem_Local && (i32)m->base == P->tmp) *m = tg_mem_offset(P->dst, m->offset);
}

TG_INTERNAL void tg__opt_place_copy(tgOpt *O, tgBlock *b, isize at) {
	tgProc *p = O->p;
	tgInstr *cp = &b->instrs.data[at];
	tgMem src;
	tgOptPlace P;
	P.O = O;
	if ((cp->flags & tgInstrFlag_Volatile) || !tg__opt_address(O, cp->b, &src) || src.kind != tgMem_Local || src.offset != 0) return;
	P.tmp = (i32)src.base;
	P.size = cp->imm;
	tgLocal const *tmp = &p->locals.data[P.tmp];
	if (tmp->size != cp->imm || tmp->over_align > 16 || tmp->aliasing || O->dbg[P.tmp]) return;
	if (!tg__opt_address(O, cp->a, &P.dst)) P.dst = tg_mem(tgMem_Reg, cp->a, 0);
	P.dst_local = P.dst.kind == tgMem_Local;
	if (P.dst.kind == tgMem_Incoming) return;
	if (P.dst_local) {
		tgLocal const *d = &p->locals.data[P.dst.base];
		if ((i32)P.dst.base == P.tmp || O->esc[P.dst.base] || d->over_align > 16 || d->aliasing || d->align < tmp->align ||
		    P.dst.offset % tmp->align != 0) return;
	} else if (O->esc[P.tmp]) {
		return;
	}
	// back to the first write
	i32 left = O->nref[P.tmp] - 1;
	isize ptr = -1; // the destination's pointer, when it is loaded after the first write
	isize i = at - 1, stop = tg_max(at - 256, (isize)0);
	i32 writes = 0;
	for (; left > 0 && i >= stop; i--) {
		tgInstr const *in = &b->instrs.data[i];
		if (!P.dst_local && ptr < 0 && in->dst == cp->a) {
			if (in->op != tgOp_Load || in->mem.kind != tgMem_Local || O->esc[in->mem.base] || (in->flags & tgInstrFlag_Volatile)) return;
			ptr = i;
			continue;
		}
		if (ptr >= 0 && in->op == tgOp_Store && in->mem.kind == tgMem_Local && in->mem.base == b->instrs.data[ptr].mem.base) return;
		if (ptr >= 0 && in->op == tgOp_MemZero && in->mem.kind == tgMem_Local && in->mem.base == b->instrs.data[ptr].mem.base) return;
		bool reads_dst = false;
		i32 n = tg__opt_place_step(&P, in, &reads_dst);
		if (n < 0 || (reads_dst && n != left)) return;
		left -= n;
		writes += n;
	}
	if (left != 0 || writes == 0) return;
	isize first = i + 1;
	for (i = first; i < at; i++) {
		tgInstr *in = &b->instrs.data[i];
		if (in->op == tgOp_Store || in->op == tgOp_MemZero) tg__opt_place_mem(&P, &in->mem);
		if (in->op != tgOp_Call) continue;
		tgCall *c = &p->calls.data[(isize)in->imm];
		for (isize k = 0; k < c->rets.count; k++) tg__opt_place_mem(&P, &c->rets.data[k].dst);
		if (c->sret_local != P.tmp + 1) continue;
		c->sret_local = (i32)P.dst.base + 1;
		O->esc[P.dst.base] = true;
		for (isize k = 0; k < c->args.count; k++) {
			if (tg__opt_arg_in_mem(&c->args.data[k]) || tg__opt_points_to(O, c->args.data[k].vreg) != P.tmp) continue;
			O->leas.data[O->lea.data[c->args.data[k].vreg]-1].mem = P.dst;
		}
	}
	tgInstr ptr_load = tg_instr(tgOp_Nop);
	if (ptr >= 0) {
		ptr_load = b->instrs.data[ptr];
		memmove(&b->instrs.data[first+1], &b->instrs.data[first], sizeof(tgInstr) * (usize)(ptr - first));
		b->instrs.data[first] = ptr_load;
	}
	*cp = tg_instr(tgOp_Nop);
	O->nref[P.tmp] = 0;
	if (P.dst_local) O->nref[P.dst.base] += writes - 1;
}

TG_INTERNAL void tg__opt_build_in_place(tgOpt *O) {
	bool moved = false;
	for (i32 bi = 0; bi < O->bc; bi++) {
		tgBlock *b = O->b[bi];
		for (isize ii = 0; ii < b->instrs.count; ii++) {
			tgOp op = b->instrs.data[ii].op;
			if (op != tgOp_MemCopy && op != tgOp_MemMove) continue;
			tg__opt_place_copy(O, b, ii);
			moved = moved || b->instrs.data[ii].op == tgOp_Nop;
		}
	}
	if (!moved) return;
	// the leas of a call's result, which may be in an earlier block
	for (i32 bi = 0; bi < O->bc; bi++) {
		tgInstrArray *is = &O->b[bi]->instrs;
		for (isize ii = 0; ii < is->count; ii++) {
			tgInstr *in = &is->data[ii];
			if (in->op == tgOp_Lea && O->lea.data[in->dst] != 0) in->mem = O->leas.data[O->lea.data[in->dst]-1].mem;
		}
	}
	tg__opt_scan_locals(O);
}

////////////////////////////////////////////////////////////////
// Reused values
////////////////////////////////////////////////////////////////

// A walk down the dominator tree. What a block computed, loaded or stored holds in the blocks it
// dominates, as long as no path between them writes the memory; a repeat goes, and its readers read
// the first value. A branch's condition is known in the block that only one of its edges reaches,
// with every compare of the same operands it decides. Divisions by a constant become
// multiplications here, so that their parts are shared too.

// One known value: of an operation, of a load, or of a condition.
typedef struct tgOptValue {
	tgOp   op;
	tgType type;
	u8     aux;
	u8     kind;  // a memory operand's
	u32    a, b, c;
	i64    imm;
	u32    ver;   // of the memory loaded, when the value was seen
	u32    epoch;
	u32    val;   // the vreg holding it
	i32    next;  // in its bucket, 1 + the index
	u32    bucket;
} tgOptValue;
TG_ARRAY(tgOptValueArray, tgOptValue);

// Keys that are no instruction's: a vreg that is known to be 0 or not, and the ways two vregs may
// compare, a mask of tgOptRel in imm.
enum { TG_OPT_TRUTH = tgOp_COUNT, TG_OPT_RELATION = tgOp_COUNT + 1 };

// How a compares to b, signed and unsigned.
enum {
	tgOptRel_EQ      = 1,
	tgOptRel_SLT_ULT = 2,
	tgOptRel_SLT_UGT = 4,
	tgOptRel_SGT_ULT = 8,
	tgOptRel_SGT_UGT = 16,
	tgOptRel_ALL     = 31,
};

static u8 const tg__opt_cond_rel[10] = {
	1, 2|4|8|16,        // EQ, NE
	2|4, 1|2|4,         // SLT, SLE
	8|16, 1|8|16,       // SGT, SGE
	2|8, 1|2|8,         // ULT, ULE
	4|16, 1|4|16,       // UGT, UGE
};

TG_INTERNAL i64 tg__opt_swap_rel(i64 r) {
	return (r & 1) | (r & 2) << 3 | (r & 16) >> 3 | (r & 4) << 1 | (r & 8) >> 1;
}

typedef struct tgOptUndo { u32 local, ver; } tgOptUndo;
TG_ARRAY(tgOptUndoArray, tgOptUndo);

typedef struct tgOptFrame { i32 block; isize values, undo; u32 mem, epoch; } tgOptFrame;

typedef struct tgOptCompare { tgCond cc; tgType type; u32 a, b; } tgOptCompare;
TG_ARRAY(tgOptCompareArray, tgOptCompare);

// What is known of a vreg, by its number.
typedef struct tgOptVreg {
	u32  map;     // the vreg its readers read
	u32  same;    // the first vreg with this value
	i32  block;   // where it is made, or -1
	i32  uses;
	i32  compare; // 1 + its tgOptCompare
	u32  load;    // 1 + the local it was loaded from
	u32  index;   // of base + (index << 0..3), the shift; the shift's own is itself
	bool address; // a load's or store's base of that shape, or its index
	bool multi;   // read in other blocks
} tgOptVreg;
TG_ARRAY(tgOptVregArray, tgOptVreg);

typedef struct tgOptWalk {
	tgOpt *           O;
	tgProc *          p;
	tgOptVregArray    v;
	tgOptValueArray   vals;
	i32 *             heads;
	u32               mask;
	u32 *             ver;   // per local
	u32               mem;   // the version of all other memory
	u32               epoch; // a new one forgets every load
	u32               last_ver;
	tgOptUndoArray    undo;
	tgOptCompareArray compares;
	i32               at;
	tgBlock           scratch;  // where the builder's calls emit
	isize             visited;  // the instructions of `scratch` being visited already
	// per block, the locals it writes, and whether it writes other memory
	i32 *             wstart;
	tgU32Array        writes;
	bool *            wmem;
	i32 *             stamp;
	tgI32Array        work;
	i64               budget; // for the walks between a block and its dominator
	bool              folded; // a branch
} tgOptWalk;

TG_INTERNAL void tg__opt_sync(tgOptWalk *W) {
	while (W->v.count < W->p->vregs.count) {
		tgOptVreg x;
		memset(&x, 0, sizeof(x));
		x.map = x.same = (u32)W->v.count;
		x.block = -1;
		tg_array_add(&W->v, x);
	}
}

TG_INTERNAL void tg__opt_count_use(void *ctx, u32 v, bool is_def) {
	tgOptWalk *W = (tgOptWalk *)ctx;
	if (v == 0) return;
	if (is_def) {
		W->v.data[v].block = W->at;
		return;
	}
	W->v.data[v].uses++;
	if (W->v.data[v].block != W->at) W->v.data[v].multi = true;
}

TG_INTERNAL void tg__opt_rename_use(void *ctx, u32 *slot, bool is_def) {
	tgOptWalk *W = (tgOptWalk *)ctx;
	if (is_def || *slot == 0) return;
	*slot = W->v.data[*slot].map;
	if (W->v.data[*slot].block != W->at) W->v.data[*slot].multi = true;
}

TG_INTERNAL void tg__opt_note_def(void *ctx, u32 v, bool is_def) {
	tgOptWalk *W = (tgOptWalk *)ctx;
	if (is_def && v != 0) W->v.data[v].block = W->at;
}

TG_INTERNAL bool tg__opt_clean_local(tgOpt const *O, tgMem const *m) {
	return m->kind == tgMem_Local && !O->esc[m->base];
}

// Whether the op writes memory, or stands for another thread's writes.
TG_INTERNAL bool tg__opt_writes_mem(tgOp op) {
	if (tg_op_is_pure(op)) return false;
	switch (op) {
	case tgOp_Nop:
	case tgOp_Loc:
	case tgOp_Scope:
	case tgOp_Load:
	case tgOp_SDiv:
	case tgOp_UDiv:
	case tgOp_SRem:
	case tgOp_URem:
	case tgOp_Jump:
	case tgOp_Branch:
	case tgOp_Ret:
	case tgOp_Unreachable:
	case tgOp_Trap:
	case tgOp_Prefetch:
	case tgOp_Sqrt:
	case tgOp_Bswap:
	case tgOp_Popcount:
	case tgOp_Ctz:
	case tgOp_Clz:
	case tgOp_AddOvf:
	case tgOp_SubOvf:
	case tgOp_MulOvf:
	case tgOp_MulHiU:
	case tgOp_FToHalf:
	case tgOp_HalfToF:
		return false;
	}
	return true;
}

// Calls f with each clean local `in` writes. Returns whether it writes other memory.
typedef void (*tgOptLocalProc)(void *ctx, u32 l);
TG_FORCEINLINE bool tg__opt_each_write(tgOpt const *O, tgInstr const *in, tgOptLocalProc f, void *ctx) {
	switch (in->op) {
	case tgOp_Store:
	case tgOp_MemZero:
		if (!tg__opt_clean_local(O, &in->mem)) return true;
		f(ctx, in->mem.base);
		return false;
	case tgOp_MemCopy:
	case tgOp_MemMove: {
		i32 l = tg__opt_points_to(O, in->a);
		if (l < 0 || O->esc[l]) return true;
		f(ctx, (u32)l);
		return false;
	}
	case tgOp_Call:
	case tgOp_Syscall: {
		tgCall const *c = &O->p->calls.data[(isize)in->imm];
		for (isize i = 0; i < c->rets.count; i++) if (tg__opt_clean_local(O, &c->rets.data[i].dst)) f(ctx, c->rets.data[i].dst.base);
		return true;
	}
	}
	return tg__opt_writes_mem(in->op);
}

// Every load of l, or of the memory that no local owns, seen so far may be stale.
TG_INTERNAL void tg__opt_kill_local(void *ctx, u32 l) {
	tgOptWalk *W = (tgOptWalk *)ctx;
	tgOptUndo u;
	u.local = l;
	u.ver = W->ver[l];
	tg_array_add(&W->undo, u);
	W->ver[l] = ++W->last_ver;
}

TG_INTERNAL void tg__opt_kill_mem(tgOptWalk *W) { W->mem = ++W->last_ver; }

TG_INTERNAL tgOptValue tg__opt_key(tgOp op, tgType type, u8 aux, u32 a, u32 b, u32 c, i64 imm) {
	tgOptValue k;
	memset(&k, 0, sizeof(k));
	k.op = op;
	k.type = type;
	k.aux = aux;
	k.a = a;
	k.b = b;
	k.c = c;
	k.imm = imm;
	return k;
}

TG_INTERNAL tgOptValue tg__opt_load_key(tgOptWalk *W, tgType type, tgMem const *m) {
	tgOptValue k = tg__opt_key(tgOp_Load, type, 0, m->kind == tgMem_Reg ? W->v.data[m->base].same : m->base, 0, 0, m->offset);
	k.kind = m->kind;
	k.ver = tg__opt_clean_local(W->O, m) ? W->ver[m->base] : W->mem;
	k.epoch = W->epoch;
	return k;
}

TG_INTERNAL u32 tg__opt_bucket(tgOptWalk const *W, tgOptValue const *k) {
	u64 h = (u64)k->op | (u64)k->type << 8 | (u64)k->aux << 16 | (u64)k->kind << 24 | (u64)k->a << 32;
	h = (h ^ ((u64)k->b << 7) ^ ((u64)k->c << 40)) * 0x9e3779b97f4a7c15ull;
	// else the stale loads of one address share a bucket
	h ^= ((u64)k->ver | (u64)k->epoch << 32) * 0xc4ceb9fe1a85ec53ull;
	// a relation is looked up without its imm
	if (k->op != TG_OPT_RELATION) h ^= (u64)k->imm * 0xff51afd7ed558ccdull;
	return (u32)(h >> 32 ^ h >> 13) & W->mask;
}

TG_INTERNAL tgOptValue const *tg__opt_find(tgOptWalk const *W, tgOptValue const *k) {
	for (i32 i = W->heads[tg__opt_bucket(W, k)]; i != 0; i = W->vals.data[i-1].next) {
		tgOptValue const *x = &W->vals.data[i-1];
		if (x->op == k->op && x->type == k->type && x->aux == k->aux && x->kind == k->kind && x->a == k->a && x->b == k->b && x->c == k->c &&
		    (x->imm == k->imm || k->op == TG_OPT_RELATION) && x->ver == k->ver && x->epoch == k->epoch) return x;
	}
	return NULL;
}

TG_INTERNAL void tg__opt_know(tgOptWalk *W, tgOptValue k, u32 val) {
	k.val = val;
	k.bucket = tg__opt_bucket(W, &k);
	k.next = W->heads[k.bucket];
	tg_array_add(&W->vals, k);
	W->heads[k.bucket] = (i32)W->vals.count;
}

TG_INTERNAL void tg__opt_leave(tgOptWalk *W, tgOptFrame const *f) {
	while (W->vals.count > f->values) {
		tgOptValue const *x = &tg_array_pop(&W->vals);
		W->heads[x->bucket] = x->next;
	}
	while (W->undo.count > f->undo) {
		tgOptUndo u = tg_array_pop(&W->undo);
		W->ver[u.local] = u.ver;
	}
	W->mem = f->mem;
	W->epoch = f->epoch;
}

TG_INTERNAL void tg__opt_alias(tgOptWalk *W, u32 v, u32 to) {
	tgProc *p = W->p;
	TG_ASSERT(W->v.data[to].map == to);
	W->v.data[v].map = to;
	W->v.data[v].same = W->v.data[to].same;
	if (p->vinfo.data[v].is_ptr) p->vinfo.data[to].is_ptr = true;
}

TG_INTERNAL void tg__opt_append(tgOptWalk *W, tgInstr const *in) {
	tg_for_each_vreg(W->p, in, tg__opt_note_def, W);
	tg_array_add(&W->O->out, *in);
}

// The dominating vreg holding the constant, or a new one.
TG_INTERNAL u32 tg__opt_const(tgOptWalk *W, tgType t, i64 k) {
	k = tg_fold_norm(t, k);
	tgOptValue key = tg__opt_key(tgOp_IConst, t, 0, 0, 0, 0, k);
	tgOptValue const *x = tg__opt_find(W, &key);
	if (x != NULL) return x->val;
	tgInstr in = tg_instr_t(tgOp_IConst, t);
	in.dst = tg_new_vreg(W->p, t);
	in.imm = k;
	W->p->vinfo.data[in.dst].is_k = true;
	W->p->vinfo.data[in.dst].k = k;
	tg__opt_sync(W);
	tg__opt_append(W, &in);
	tg__opt_know(W, key, in.dst);
	return in.dst;
}

// The ways a and b, by their first vregs, may compare here.
TG_INTERNAL i64 tg__opt_relation(tgOptWalk *W, tgType t, u32 a, u32 b) {
	bool swap = a > b;
	tgOptValue key = tg__opt_key(TG_OPT_RELATION, t, 0, swap ? b : a, swap ? a : b, 0, 0);
	tgOptValue const *x = tg__opt_find(W, &key);
	if (x == NULL) return tgOptRel_ALL;
	return swap ? tg__opt_swap_rel(x->imm) : x->imm;
}

// a <cc> b when it is known here, else -1.
TG_INTERNAL i32 tg__opt_decide(tgOptWalk *W, tgCond cc, tgType t, u32 a, u32 b) {
	i32 k = tg_fold_cmp(W->p, cc, t, a, b);
	if (k >= 0) return k;
	a = W->v.data[a].same;
	b = W->v.data[b].same;
	i64 rel = a == b ? tgOptRel_EQ : tg__opt_relation(W, t, a, b);
	i64 yes = rel & tg__opt_cond_rel[cc];
	return yes == rel ? 1 : yes == 0 ? 0 : -1;
}

// Whether v is known to be zero (0) or not (1) here, else -1.
TG_INTERNAL i32 tg__opt_truth(tgOptWalk *W, u32 v) {
	i64 k = 0;
	if (tg_known(W->p, v, &k)) return (k & 0xff) != 0;
	tgOptValue key = tg__opt_key(TG_OPT_TRUTH, 0, 0, W->v.data[v].same, 0, 0, 0);
	tgOptValue const *x = tg__opt_find(W, &key);
	return x != NULL ? (i32)x->val : -1;
}

TG_INTERNAL void tg__opt_learn(tgOptWalk *W, u32 cond, bool truth) {
	tg__opt_know(W, tg__opt_key(TG_OPT_TRUTH, 0, 0, W->v.data[cond].same, 0, 0, 0), truth);
	if (W->v.data[cond].compare == 0) return;
	tgOptCompare const *c = &W->compares.data[W->v.data[cond].compare-1];
	i64 rel = tg__opt_cond_rel[c->cc];
	if (!truth) rel = ~rel & tgOptRel_ALL;
	rel &= tg__opt_relation(W, c->type, c->a, c->b);
	if (rel == 0) return; // this block never runs
	bool swap = c->a > c->b;
	tg__opt_know(W, tg__opt_key(TG_OPT_RELATION, c->type, 0, swap ? c->b : c->a, swap ? c->a : c->b, 0, swap ? tg__opt_swap_rel(rel) : rel), 0);
}

// Forgets what the paths from b's dominator to b, b's own loops among them, may write.
TG_INTERNAL void tg__opt_join(tgOptWalk *W, i32 b) {
	tgOpt *O = W->O;
	i32 dom = O->idom[b];
	bool mem = false;
	W->work.count = 0;
	for (i32 k = O->pred_start[b]; k < O->pred_start[b+1]; k++) tg_array_add(&W->work, O->preds[k]);
	while (W->work.count > 0) {
		i32 x = tg_array_pop(&W->work);
		if (x == dom || W->stamp[x] == b) continue;
		W->stamp[x] = b;
		if (--W->budget < 0) {
			W->epoch = ++W->last_ver;
			return;
		}
		mem = mem || W->wmem[x];
		for (i32 k = W->wstart[x]; k < W->wstart[x+1]; k++) tg__opt_kill_local(W, W->writes.data[k]);
		for (i32 k = O->pred_start[x]; k < O->pred_start[x+1]; k++) tg_array_add(&W->work, O->preds[k]);
	}
	if (mem) tg__opt_kill_mem(W);
}

TG_INTERNAL void tg__opt_visit(tgOptWalk *W, tgInstr in, bool fresh);

// Visits what a builder call left in the scratch block, and gives the vreg holding its result.
TG_INTERNAL u32 tg__opt_flush(tgOptWalk *W, u32 r) {
	isize first = W->visited, end = W->scratch.instrs.count;
	tg__opt_sync(W);
	W->visited = end; // a visit may call the builder too
	for (isize i = first; i < end; i++) tg__opt_visit(W, W->scratch.instrs.data[i], true);
	W->visited = W->scratch.instrs.count = first;
	return W->v.data[r].map;
}

TG_INTERNAL u32 tg__opt_bin(tgOptWalk *W, tgOp op, tgType t, u32 a, u32 b) {
	return tg__opt_flush(W, tg_binop(W->p, op, t, a, b));
}

TG_INTERNAL u32 tg__opt_shift(tgOptWalk *W, tgOp op, tgType t, u32 a, i32 n) {
	return n == 0 ? a : tg__opt_bin(W, op, t, a, tg__opt_const(W, t, n));
}

TG_INTERNAL u32 tg__opt_mulhi(tgOptWalk *W, u32 a, u64 m) {
	tgInstr in = tg_instr_t(tgOp_MulHiU, tgType_I64);
	in.a = a;
	in.b = tg__opt_const(W, tgType_I64, (i64)m);
	in.dst = tg_new_vreg(W->p, tgType_I64);
	tg__opt_sync(W);
	tg__opt_visit(W, in, true);
	return W->v.data[in.dst].map;
}

////////////////////////////////////////////////////////////////
// Divisions by a constant
////////////////////////////////////////////////////////////////

// Granlund and Montgomery, "Division by Invariant Integers using Multiplication", with the
// constants computed as in Warren's "Hacker's Delight", chapter 10.

typedef struct tgOptMagic { u64 m; i32 s; bool add; } tgOptMagic;

// n / d = (n*m) >> (64 + s) for every unsigned 64 bit n; with `add`, m has a 65th bit set.
TG_INTERNAL tgOptMagic tg__opt_magic_u64(u64 d) {
	u64 const top = 1ull << 63;
	tgOptMagic r;
	r.add = false;
	u64 nc = ~0ull - (0ull - d) % d;
	i32 p = 63;
	u64 q1 = top/nc, r1 = top - q1*nc;
	u64 q2 = (top - 1)/d, r2 = (top - 1) - q2*d;
	u64 delta;
	do {
		p++;
		if (r1 >= nc - r1) { q1 = 2*q1 + 1; r1 = 2*r1 - nc; }
		else               { q1 = 2*q1;     r1 = 2*r1; }
		if (r2 + 1 >= d - r2) {
			if (q2 >= top - 1) r.add = true;
			q2 = 2*q2 + 1;
			r2 = 2*r2 + 1 - d;
		} else {
			if (q2 >= top) r.add = true;
			q2 = 2*q2;
			r2 = 2*r2 + 1;
		}
		delta = d - 1 - r2;
	} while (p < 128 && (q1 < delta || (q1 == delta && r1 == 0)));
	r.m = q2 + 1;
	r.s = p - 64;
	return r;
}

// For a signed n of w bits and d >= 2 below 2^(w-1): n / d = (n*m) >> (w + s), rounded down, plus
// one when n is negative. m is unsigned, below 2^w.
TG_INTERNAL tgOptMagic tg__opt_magic_s(u64 d, i32 w) {
	u64 const top = 1ull << (w - 1);
	tgOptMagic r;
	r.add = false;
	u64 nc = top - 1 - top % d;
	i32 p = w - 1;
	u64 q1 = top/nc, r1 = top - q1*nc;
	u64 q2 = top/d,  r2 = top - q2*d;
	u64 delta;
	do {
		p++;
		q1 = 2*q1;
		r1 = 2*r1;
		if (r1 >= nc) { q1++; r1 -= nc; }
		q2 = 2*q2;
		r2 = 2*r2;
		if (r2 >= d) { q2++; r2 -= d; }
		delta = d - r2;
	} while (q1 < delta || (q1 == delta && r1 == 0));
	r.m = q2 + 1;
	r.s = p - w;
	return r;
}

TG_INTERNAL u32 tg__opt_widen(tgOptWalk *W, tgOp op, u32 a) {
	return tg__opt_flush(W, tg_convop(W->p, op, tgType_I64, tgType_I32, a));
}

TG_INTERNAL u32 tg__opt_narrow(tgOptWalk *W, u32 a) {
	return tg__opt_flush(W, tg_convop(W->p, tgOp_Trunc, tgType_I32, tgType_I64, a));
}

// n / d for an unsigned d that is no power of two.
TG_INTERNAL u32 tg__opt_udiv(tgOptWalk *W, tgType t, u32 n, u64 d) {
	if (t == tgType_I32) {
		// n * ceil(2^64 / d) is off by less than 2^64 / d for every 32 bit n
		return tg__opt_narrow(W, tg__opt_mulhi(W, tg__opt_widen(W, tgOp_Zext, n), ~0ull/d + 1));
	}
	tgOptMagic g = tg__opt_magic_u64(d);
	u32 h = tg__opt_mulhi(W, n, g.m);
	if (!g.add) return tg__opt_shift(W, tgOp_LShr, t, h, g.s);
	u32 rest = tg__opt_shift(W, tgOp_LShr, t, tg__opt_bin(W, tgOp_Sub, t, n, h), 1);
	return tg__opt_shift(W, tgOp_LShr, t, tg__opt_bin(W, tgOp_Add, t, rest, h), g.s - 1);
}

// The bias that makes an arithmetic shift by k round n toward zero: 2^k - 1 when n is negative.
TG_INTERNAL u32 tg__opt_round_bias(tgOptWalk *W, tgType t, u32 n, i32 k) {
	i32 w = 8*tg_type_size(t);
	if (k == 1) return tg__opt_shift(W, tgOp_LShr, t, n, w - 1);
	u32 sign = tg__opt_shift(W, tgOp_AShr, t, n, w - 1);
	if (k >= 32) return tg__opt_shift(W, tgOp_LShr, t, sign, w - k);
	return tg__opt_bin(W, tgOp_And, t, sign, tg__opt_const(W, t, (i64)((1ull << k) - 1)));
}

// n / d for a signed d other than 0, 1 and -1.
TG_INTERNAL u32 tg__opt_sdiv(tgOptWalk *W, tgType t, u32 n, i64 d) {
	i32 w = 8*tg_type_size(t);
	u64 ad = (d < 0 ? 0ull - (u64)d : (u64)d) & tg_width_mask(t);
	u32 k = 0;
	if (tg_is_pow2_u64(ad, &k)) {
		u32 q = tg__opt_shift(W, tgOp_AShr, t, tg__opt_bin(W, tgOp_Add, t, n, tg__opt_round_bias(W, t, n, (i32)k)), (i32)k);
		return d > 0 ? q : tg__opt_flush(W, tg_unop(W->p, tgOp_Neg, t, q));
	}
	tgOptMagic g = tg__opt_magic_s(ad, w);
	u32 sign = tg__opt_shift(W, tgOp_AShr, t, n, w - 1), q;
	if (t == tgType_I32) {
		u32 wide = tg__opt_bin(W, tgOp_Mul, tgType_I64, tg__opt_widen(W, tgOp_Sext, n), tg__opt_const(W, tgType_I64, (i64)g.m));
		q = tg__opt_narrow(W, tg__opt_shift(W, tgOp_AShr, tgType_I64, wide, 32 + g.s));
	} else {
		// the high half with a signed n: 2^64 * m too much when n is negative
		u32 fix = tg__opt_bin(W, tgOp_And, t, sign, tg__opt_const(W, t, (i64)g.m));
		q = tg__opt_shift(W, tgOp_AShr, t, tg__opt_bin(W, tgOp_Sub, t, tg__opt_mulhi(W, n, g.m), fix), g.s);
	}
	return d > 0 ? tg__opt_bin(W, tgOp_Sub, t, q, sign) : tg__opt_bin(W, tgOp_Sub, t, sign, q);
}

// The value of a division or remainder by the constant d, or 0 to leave it to the cpu: a zero
// divisor and -1 may trap.
TG_INTERNAL u32 tg__opt_divide(tgOptWalk *W, tgInstr const *in, i64 d) {
	tgType t = in->type;
	bool sgn = in->op == tgOp_SDiv || in->op == tgOp_SRem;
	bool rem = in->op == tgOp_SRem || in->op == tgOp_URem;
	if ((t != tgType_I32 && t != tgType_I64) || d == 0 || (sgn && d == -1)) return 0;
	u32 n = in->a, k = 0;
	if (d == 1) return rem ? tg__opt_const(W, t, 0) : n;
	u64 ud = (u64)d & tg_width_mask(t);
	if (!sgn && tg_is_pow2_u64(ud, &k)) {
		return rem ? tg__opt_bin(W, tgOp_And, t, n, tg__opt_const(W, t, (i64)(ud - 1))) : tg__opt_shift(W, tgOp_LShr, t, n, (i32)k);
	}
	u64 ad = (d < 0 ? 0ull - (u64)d : (u64)d) & tg_width_mask(t);
	if (sgn && rem && tg_is_pow2_u64(ad, &k)) {
		u32 bias = tg__opt_round_bias(W, t, n, (i32)k);
		u32 low = tg__opt_bin(W, tgOp_And, t, tg__opt_bin(W, tgOp_Add, t, n, bias), tg__opt_const(W, t, (i64)(ad - 1)));
		return tg__opt_bin(W, tgOp_Sub, t, low, bias);
	}
	if (!rem) return sgn ? tg__opt_sdiv(W, t, n, d) : tg__opt_udiv(W, t, n, ud);
	// the quotient may be there already
	tgOptValue key = tg__opt_key(sgn ? tgOp_SDiv : tgOp_UDiv, t, 0, W->v.data[n].same, W->v.data[in->b].same, 0, 0);
	tgOptValue const *x = tg__opt_find(W, &key);
	u32 q = x != NULL ? x->val : 0;
	if (q == 0) {
		q = sgn ? tg__opt_sdiv(W, t, n, d) : tg__opt_udiv(W, t, n, ud);
		tg__opt_know(W, key, q);
	}
	return tg__opt_bin(W, tgOp_Sub, t, n, tg__opt_bin(W, tgOp_Mul, t, q, in->b));
}

////////////////////////////////////////////////////////////////
// The walk's instructions
////////////////////////////////////////////////////////////////

// The operands of an operation whose result depends on nothing else, or 0.
TG_INTERNAL i32 tg__opt_operands(tgOp op) {
	switch (op) {
	case tgOp_Add: case tgOp_Sub: case tgOp_Mul:
	case tgOp_SDiv: case tgOp_UDiv: case tgOp_SRem: case tgOp_URem:
	case tgOp_And: case tgOp_Or: case tgOp_Xor:
	case tgOp_Shl: case tgOp_LShr: case tgOp_AShr:
	case tgOp_FAdd: case tgOp_FSub: case tgOp_FMul: case tgOp_FDiv:
	case tgOp_ICmp: case tgOp_FCmp: case tgOp_MulHiU:
		return 2;
	case tgOp_Neg: case tgOp_Not: case tgOp_FNeg:
	case tgOp_Zext: case tgOp_Sext: case tgOp_Trunc:
	case tgOp_SIToF: case tgOp_UIToF: case tgOp_FToSI: case tgOp_FToUI:
	case tgOp_FExt: case tgOp_FTrunc: case tgOp_Bitcast:
	case tgOp_Sqrt: case tgOp_Bswap: case tgOp_Popcount: case tgOp_Ctz: case tgOp_Clz:
		return 1;
	case tgOp_Select: case tgOp_Fma:
		return 3;
	}
	return 0;
}

TG_INTERNAL bool tg__opt_commutes(tgInstr const *in) {
	switch (in->op) {
	case tgOp_Add: case tgOp_Mul: case tgOp_And: case tgOp_Or: case tgOp_Xor:
	case tgOp_MulHiU: // no float operation: of two NaNs the first one's bits are the result
		return true;
	case tgOp_ICmp:
		return in->aux == tgCond_EQ || in->aux == tgCond_NE;
	}
	return false;
}

// The value of `in` from the builder's folding, now that an operand turned out to be a constant or
// a sum with one; 0: no better than `in`.
TG_INTERNAL u32 tg__opt_refold(tgOptWalk *W, tgInstr const *in) {
	tgProc *p = W->p;
	i64 k = 0;
	bool ka = tg_known(p, in->a, &k);
	switch (in->op) {
	case tgOp_Add: case tgOp_Sub: case tgOp_Mul:
	case tgOp_And: case tgOp_Or: case tgOp_Xor:
	case tgOp_Shl: case tgOp_LShr: case tgOp_AShr:
	case tgOp_SDiv: case tgOp_UDiv: case tgOp_SRem: case tgOp_URem:
		if (!ka && !tg_known(p, in->b, &k)) return 0;
		return tg__opt_bin(W, in->op, in->type, in->a, in->b);
	case tgOp_Neg: case tgOp_Not:
		return ka ? tg__opt_flush(W, tg_unop(p, in->op, in->type, in->a)) : 0;
	case tgOp_Zext: case tgOp_Sext: case tgOp_Trunc:
		return ka ? tg__opt_flush(W, tg_convop(p, in->op, in->type, (tgType)in->aux, in->a)) : 0;
	}
	return 0;
}

// The other loads of a store's memory that it leaves as they are: beside it, from the same base.
TG_INTERNAL void tg__opt_store_over(tgOptWalk *W, tgInstr const *in, i64 size) {
	tgMem const *m = &in->mem;
	bool clean = tg__opt_clean_local(W->O, m);
	tgOptValue keep[8];
	i32 n = 0;
	if (!clean ? m->kind == tgMem_Reg : W->p->locals.data[m->base].size > size) {
		tgOptValue const now = tg__opt_load_key(W, in->type, m);
		for (isize i = W->vals.count-1; i >= 0 && i >= W->vals.count-32 && n < 8; i--) {
			tgOptValue const *x = &W->vals.data[i];
			if (x->op != tgOp_Load || x->kind != now.kind || x->a != now.a || x->ver != now.ver || x->epoch != now.epoch) continue;
			if (x->imm + tg_type_size(x->type) <= now.imm || now.imm + size <= x->imm) keep[n++] = *x;
		}
	}
	if (clean) tg__opt_kill_local(W, m->base);
	else tg__opt_kill_mem(W);
	while (n-- > 0) {
		keep[n].ver = clean ? W->ver[m->base] : W->mem;
		tg__opt_know(W, keep[n], keep[n].val);
	}
}

TG_INTERNAL void tg__opt_visit_load(tgOptWalk *W, tgInstr const *in) {
	tgProc *p = W->p;
	bool clean = tg__opt_clean_local(W->O, &in->mem);
	if ((in->flags & tgInstrFlag_Volatile) || in->type == tgType_V128 || p->vregs.data[in->dst] != in->type) {
		tg__opt_append(W, in);
		return;
	}
	tgOptValue key = tg__opt_load_key(W, in->type, &in->mem);
	tgOptValue const *x = tg__opt_find(W, &key);
	if (x != NULL) {
		u32 val = x->val;
		tgOptVreg const *v = &W->v.data[val];
		i64 k = 0;
		// A value that only its own block needs so far would take a second register next to the
		// local's: the load stays, but counts as the same value.
		if (!clean || v->block == W->at || (v->multi && v->load != in->mem.base + 1) || W->O->nwr[in->mem.base] <= 1 || tg_known(p, val, &k)) {
			tg__opt_alias(W, in->dst, val);
			return;
		}
		W->v.data[in->dst].same = v->same;
		W->v.data[in->dst].compare = v->compare;
	}
	if (clean) W->v.data[in->dst].load = in->mem.base + 1;
	tg__opt_append(W, in);
	tg__opt_know(W, key, in->dst);
}

// `in` reads what the vregs it names map to already, unless it is `fresh` from the walk itself.
TG_INTERNAL void tg__opt_visit(tgOptWalk *W, tgInstr in, bool fresh) {
	tgProc *p = W->p;
	tgOpt *O = W->O;
	u32 a = in.a, b = in.b;
	i64 k = 0;
	tg_for_each_vreg_slot(p, &in, tg__opt_rename_use, W);
	switch (in.op) {
	case tgOp_Nop:
		if (in.imm != 0) tg__opt_append(W, &in);
		return;
	case tgOp_IConst: {
		tgOptValue key = tg__opt_key(tgOp_IConst, in.type, 0, 0, 0, 0, tg_fold_norm(in.type, in.imm));
		tgOptValue const *x = tg__opt_find(W, &key);
		if (x != NULL && p->vregs.data[in.dst] == in.type) {
			tg__opt_alias(W, in.dst, x->val);
			return;
		}
		tg__opt_append(W, &in);
		if (p->vregs.data[in.dst] == in.type && p->vinfo.data[in.dst].is_k) tg__opt_know(W, key, in.dst);
		return;
	}
	case tgOp_FConst: {
		tgOptValue key = tg__opt_key(tgOp_FConst, in.type, 0, 0, 0, 0, in.imm);
		tgOptValue const *x = tg__opt_find(W, &key);
		// made again in each block, which costs less than a register across them
		if (x != NULL && W->v.data[x->val].block == W->at) {
			tg__opt_alias(W, in.dst, x->val);
			return;
		}
		tg__opt_append(W, &in);
		tg__opt_know(W, key, in.dst);
		return;
	}
	case tgOp_Copy:
		if (p->vregs.data[in.dst] == p->vregs.data[in.a] && in.type == p->vregs.data[in.a]) {
			tg__opt_alias(W, in.dst, in.a);
			return;
		}
		tg__opt_append(W, &in);
		return;
	case tgOp_Lea: {
		tgOptValue key = tg__opt_key(tgOp_Lea, in.type, 0, in.mem.kind == tgMem_Reg ? W->v.data[in.mem.base].same : in.mem.base, 0, 0, in.mem.offset);
		key.kind = in.mem.kind;
		tgOptValue const *x = tg__opt_find(W, &key);
		if (x != NULL) {
			tg__opt_alias(W, in.dst, x->val);
			return;
		}
		tg__opt_append(W, &in);
		tg__opt_know(W, key, in.dst);
		return;
	}
	case tgOp_Load:
		tg__opt_visit_load(W, &in);
		return;
	case tgOp_Store: {
		bool plain = !(in.flags & tgInstrFlag_Volatile) && in.type != tgType_V128 && p->vregs.data[in.a] == in.type;
		if (plain && tg__opt_clean_local(O, &in.mem) && !O->dbg[in.mem.base]) {
			// the local holds it already
			tgOptValue key = tg__opt_load_key(W, in.type, &in.mem);
			tgOptValue const *x = tg__opt_find(W, &key);
			if (x != NULL && W->v.data[x->val].same == W->v.data[in.a].same) return;
		}
		tg__opt_store_over(W, &in, tg_type_size(in.type));
		tg__opt_append(W, &in);
		if (plain) tg__opt_know(W, tg__opt_load_key(W, in.type, &in.mem), in.a);
		return;
	}
	case tgOp_Branch: {
		i32 truth = tg__opt_truth(W, in.a);
		if (truth >= 0) {
			tg__opt_set_jump(&in, truth ? (i32)in.imm : (i32)in.c);
			W->folded = true;
		}
		tg__opt_append(W, &in);
		return;
	}
	case tgOp_Select: {
		i32 truth = tg__opt_truth(W, in.a);
		u32 v = truth > 0 || in.b == in.c ? in.b : truth == 0 ? in.c : 0;
		if (v != 0 && p->vregs.data[v] == p->vregs.data[in.dst]) {
			tg__opt_alias(W, in.dst, v);
			return;
		}
		break;
	}
	case tgOp_ICmp: {
		i32 known = tg__opt_decide(W, in.aux, in.type, in.a, in.b);
		if (known >= 0) {
			tg__opt_alias(W, in.dst, tg__opt_const(W, tgType_I8, known));
			return;
		}
		break;
	}
	}
	i32 n = tg__opt_operands(in.op);
	if (n == 0) {
		if (tg__opt_each_write(O, &in, tg__opt_kill_local, W)) tg__opt_kill_mem(W);
		tg__opt_append(W, &in);
		return;
	}
	if (!fresh && W->v.data[in.dst].uses == 0 && (tg_op_is_pure(in.op) || in.op == tgOp_MulHiU)) return;
	bool typed = p->vregs.data[in.dst] == (in.op == tgOp_ICmp || in.op == tgOp_FCmp ? tgType_I8 : in.type);
	bool address = W->v.data[in.dst].address && !tg_known(p, in.a, &k);
	if (!fresh && !address && typed && (in.a != a || (n == 2 && in.b != b))) {
		u32 v = tg__opt_refold(W, &in);
		if (v != 0) {
			tg__opt_alias(W, in.dst, v);
			return;
		}
	}
	u32 x = W->v.data[in.a].same, y = n >= 2 ? W->v.data[in.b].same : 0, z = n == 3 ? W->v.data[in.c].same : 0;
	if (x > y && tg__opt_commutes(&in)) {
		u32 t = x;
		x = y;
		y = t;
	}
	tgOptValue key = tg__opt_key(in.op, in.type, in.aux, x, y, z, 0);
	tgOptValue const *e = typed ? tg__opt_find(W, &key) : NULL;
	bool cmp = in.op == tgOp_ICmp || in.op == tgOp_FCmp;
	if (e != NULL && address) {
		W->v.data[in.dst].same = W->v.data[e->val].same;
		tg__opt_append(W, &in);
		return;
	}
	// a compare next to its branch costs less than its result in a register
	if (e != NULL && (!cmp || W->v.data[e->val].block == W->at)) {
		tg__opt_alias(W, in.dst, e->val);
		return;
	}
	if (typed && (in.op == tgOp_SDiv || in.op == tgOp_UDiv || in.op == tgOp_SRem || in.op == tgOp_URem) && tg_known(p, in.b, &k)) {
		u32 v = 0;
		if (!fresh && W->v.data[in.dst].uses == 0 && k != 0 && k != -1) return;
		v = tg__opt_divide(W, &in, k);
		if (v != 0) {
			tg__opt_alias(W, in.dst, v);
			tg__opt_know(W, key, v);
			return;
		}
	}
	if (in.op == tgOp_ICmp) {
		tgOptCompare c;
		c.cc = in.aux;
		c.type = in.type;
		c.a = W->v.data[in.a].same;
		c.b = W->v.data[in.b].same;
		tg_array_add(&W->compares, c);
		W->v.data[in.dst].compare = (i32)W->compares.count;
	}
	tg__opt_append(W, &in);
	if (typed) tg__opt_know(W, key, in.dst);
}

TG_INTERNAL void tg__opt_note_write(void *ctx, u32 l) {
	tgOptWalk *W = (tgOptWalk *)ctx;
	// repeats in a block matter little, those next to each other are common
	if (W->writes.count > W->wstart[W->at] && *tg_array_last(&W->writes) == l) return;
	tg_array_add(&W->writes, l);
}

// Finds the addresses of array elements. Both cpus compute one inside the load or store, which is
// lost once two accesses share it.
TG_INTERNAL void tg__opt_note_address(tgOptWalk *W, tgInstr const *in) {
	tgOptVreg *v = W->v.data;
	i64 k = 0;
	if (in->op == tgOp_Shl) {
		if (tg_known(W->p, in->b, &k) && k >= 0 && k <= 3) v[in->dst].index = in->dst;
	} else if (in->op == tgOp_Add) {
		if (v[in->b].index == in->b) v[in->dst].index = in->b;
		else if (v[in->a].index == in->a) v[in->dst].index = in->a;
	} else if ((in->op == tgOp_Load || in->op == tgOp_Store) && in->mem.kind == tgMem_Reg) {
		u32 index = v[in->mem.base].index;
		if (index == 0 || index == in->mem.base) return;
		v[in->mem.base].address = true;
		v[index].address = true;
	}
}

// Returns whether it folded a branch.
TG_INTERNAL bool tg__opt_reuse_values(tgOpt *O) {
	tgProc *p = O->p;
	tgOptWalk W;
	memset(&W, 0, sizeof(W));
	W.O = O;
	W.p = p;
	W.v.arena = W.vals.arena = W.undo.arena = W.compares.arena = W.writes.arena = W.work.arena = O->a;
	W.scratch.instrs.arena = O->a;
	tg_array_reserve(&W.v, p->vregs.count + 64);
	tg__opt_sync(&W);
	W.ver = tg_alloc_items(O->a, u32, p->locals.count);
	W.wstart = tg_alloc_items(O->a, i32, O->bc + 1);
	W.wmem = tg_alloc_items(O->a, bool, O->bc);
	W.stamp = tg_alloc_items(O->a, i32, O->bc);
	W.budget = 64*(i64)O->bc;
	isize instrs = 0;
	for (W.at = 0; W.at < O->bc; W.at++) {
		tgInstrArray const *is = &O->b[W.at]->instrs;
		W.wstart[W.at] = (i32)W.writes.count;
		instrs += is->count;
		for (isize ii = 0; ii < is->count; ii++) {
			tg_for_each_vreg(p, &is->data[ii], tg__opt_count_use, &W);
			tg__opt_note_address(&W, &is->data[ii]);
			if (tg__opt_each_write(O, &is->data[ii], tg__opt_note_write, &W)) W.wmem[W.at] = true;
		}
	}
	W.wstart[O->bc] = (i32)W.writes.count;
	// a sum whose base went away since the builder noted it folds no more
	for (isize v = 1; v < p->vregs.count; v++) {
		tgVregInfo *i = &p->vinfo.data[v];
		if (i->kbase != 0 && W.v.data[i->kbase].block < 0) i->kbase = 0;
	}
	W.mask = 63;
	while (W.mask < (1u << 14) - 1 && (isize)W.mask < instrs) W.mask = 2*W.mask + 1;
	W.heads = tg_alloc_items(O->a, i32, W.mask + 1);

	i32 *pre = tg_alloc_items(O->a, i32, O->bc);
	for (i32 i = 0; i < O->bc; i++) pre[O->tin[i]] = i;
	tgOptFrame *frames = tg_alloc_items(O->a, tgOptFrame, O->bc);
	i32 depth = 0;
	tgBlock *curr = p->curr;
	p->curr = &W.scratch;
	for (i32 i = 0; i < O->bc; i++) {
		i32 at = W.at = pre[i];
		while (depth > 0 && !tg__opt_dom(O, frames[depth-1].block, at)) tg__opt_leave(&W, &frames[--depth]);
		tgOptFrame *f = &frames[depth++];
		f->block = at;
		f->values = W.vals.count;
		f->undo = W.undo.count;
		f->mem = W.mem;
		f->epoch = W.epoch;
		i32 np = O->pred_start[at+1] - O->pred_start[at];
		if (at != 0 && np > 1) {
			tg__opt_join(&W, at);
		} else if (at != 0) {
			tgInstr const *br = tg__opt_last(O->b[O->idom[at]]);
			if (br->op == tgOp_Branch && br->imm != (i64)br->c) tg__opt_learn(&W, br->a, br->imm == O->b[at]->index);
		}
		O->out.count = 0;
		tgInstrArray const *is = &O->b[at]->instrs;
		for (isize ii = 0; ii < is->count; ii++) tg__opt_visit(&W, is->data[ii], false);
		tg__opt_set_instrs(O->b[at], &O->out);
	}
	p->curr = curr;
	return W.folded;
}

////////////////////////////////////////////////////////////////
// Loop invariants
////////////////////////////////////////////////////////////////

// An operation that every trip around a loop runs, on operands from outside the loop, moves in
// front of the loop, and so does a load of a local that the loop does not write. Neither can trap.
// Inner loops go first, so that a value moves out as far as it can.

typedef struct tgOptMotion {
	tgOpt *      O;
	tgI32Array   def;     // vreg -> 2 * the place of its block; one less for a block made before it. -1: none
	i32 *        written; // local -> 1 + the last loop seen writing it
	tgBlock **   pre;     // place -> the block made before it
	i32          loop, lo, hi;
	i32          at;
	bool         ok;
	tgInstrArray moved;
} tgOptMotion;

TG_INTERNAL void tg__opt_note_place(void *ctx, u32 v, bool is_def) {
	tgOptMotion *M = (tgOptMotion *)ctx;
	if (is_def && v != 0) M->def.data[v] = M->at;
}

TG_INTERNAL void tg__opt_note_loop_write(void *ctx, u32 l) {
	tgOptMotion *M = (tgOptMotion *)ctx;
	M->written[l] = M->loop + 1;
}

TG_INTERNAL bool tg__opt_in_loop(tgOptMotion const *M, u32 v) { return M->def.data[v] >= M->lo && M->def.data[v] < M->hi; }

TG_INTERNAL void tg__opt_check_operand(void *ctx, u32 v, bool is_def) {
	tgOptMotion *M = (tgOptMotion *)ctx;
	i64 k = 0;
	if (is_def || v == 0 || !tg__opt_in_loop(M, v)) return;
	if (!tg_known(M->O->p, v, &k) && M->O->lea.data[v] == 0) M->ok = false;
}

TG_INTERNAL bool tg__opt_moves(tgOptMotion *M, tgInstr const *in) {
	switch (in->op) {
	case tgOp_Load:
		return !(in->flags & tgInstrFlag_Volatile) && tg__opt_clean_local(M->O, &in->mem) && M->written[in->mem.base] != M->loop + 1;
	case tgOp_Lea:
		if (in->mem.kind == tgMem_Local || in->mem.kind == tgMem_Incoming) return false; // free at each use
		break;
	case tgOp_IConst:
	case tgOp_FConst:
	case tgOp_Copy:
	case tgOp_Param:
	case tgOp_ICmp: // free next to its branch
	case tgOp_FCmp:
		return false;
	case tgOp_MulHiU:
		break;
	default:
		if (!tg_op_is_pure(in->op)) return false;
		break;
	}
	M->ok = true;
	tg_for_each_vreg(M->O->p, in, tg__opt_check_operand, M);
	return M->ok;
}

typedef struct tgOptRemake { tgOptMotion *M; i32 def; } tgOptRemake;

// A constant or address made in the loop is made again for an operation that leaves it.
TG_INTERNAL void tg__opt_remake(void *ctx, u32 *slot, bool is_def) {
	tgOptRemake *R = (tgOptRemake *)ctx;
	tgOptMotion *M = R->M;
	tgProc *p = M->O->p;
	i64 k = 0;
	if (is_def || *slot == 0 || !tg__opt_in_loop(M, *slot)) return;
	bool is_k = tg_known(p, *slot, &k);
	tgInstr in = tg_instr_t(is_k ? tgOp_IConst : tgOp_Lea, p->vregs.data[*slot]);
	in.dst = tg_new_vreg(p, in.type);
	p->vinfo.data[in.dst] = p->vinfo.data[*slot];
	p->vinfo.data[in.dst].kbase = p->vinfo.data[in.dst].suma = p->vinfo.data[in.dst].sumb = 0;
	if (is_k) in.imm = k;
	else in.mem = M->O->leas.data[M->O->lea.data[*slot]-1].mem;
	tg_array_add(&M->moved, in);
	tg_array_add(&M->def, R->def);
	tg_array_add(&M->O->lea, M->O->lea.data[*slot]);
	*slot = in.dst;
}

// `cap` operations at most: each keeps a register for the whole loop. Loads go past the cap, since
// each saves a memory access per round.
TG_INTERNAL void tg__opt_move_block(tgOptMotion *M, tgBlock *b, i32 def, i32 *cap) {
	isize n = 0;
	for (isize ii = 0; ii < b->instrs.count; ii++) {
		tgInstr in = b->instrs.data[ii];
		if ((*cap > 0 || in.op == tgOp_Load) && tg__opt_moves(M, &in)) {
			tgOptRemake R;
			R.M = M;
			R.def = def;
			tg_for_each_vreg_slot(M->O->p, &in, tg__opt_remake, &R);
			M->def.data[in.dst] = def;
			tg_array_add(&M->moved, in);
			if (in.op != tgOp_Load) (*cap)--;
			continue;
		}
		b->instrs.data[n++] = in;
	}
	b->instrs.count = n;
}

TG_INTERNAL void tg__opt_move_invariants(tgOpt *O) {
	tgProc *p = O->p;
	if (O->loops.count == 0) return;
	tgOptMotion M;
	memset(&M, 0, sizeof(M));
	M.O = O;
	M.moved.arena = O->a;
	isize vn = p->vregs.count, instrs = 0;
	tg_array_make(O->a, &M.def, vn);
	memset(M.def.data, 0xff, sizeof(i32) * (usize)vn);
	M.written = tg_alloc_items(O->a, i32, p->locals.count);
	M.pre = tg_alloc_items(O->a, tgBlock *, O->bc);
	for (i32 i = 0; i < O->bc; i++) {
		tgInstrArray const *is = &O->b[i]->instrs;
		M.at = 2*i;
		instrs += is->count;
		for (isize ii = 0; ii < is->count; ii++) tg_for_each_vreg(p, &is->data[ii], tg__opt_note_place, &M);
	}
	isize budget = 16*instrs;
	bool made = false;
	for (i32 li = 0; li < O->loops.count; li++) {
		tgOptLoop const *l = &O->loops.data[li];
		i32 h = l->head;
		if (h == 0) continue; // nothing comes before the entry block
		M.loop = li;
		M.lo = 2*h;
		M.hi = 2*(h + l->count);
		for (i32 i = h; i < h + l->count; i++) {
			tgInstrArray const *is = &O->b[i]->instrs;
			budget -= is->count;
			for (isize ii = 0; ii < is->count; ii++) tg__opt_each_write(O, &is->data[ii], tg__opt_note_loop_write, &M);
		}
		if (budget < 0) break;
		i32 outside = 0, from = -1;
		for (i32 k = O->pred_start[h]; k < O->pred_start[h+1]; k++) {
			i32 x = O->preds[k];
			if (x >= h && x < h + l->count) continue;
			outside++;
			from = x;
		}
		bool in_place = outside == 1 && tg__opt_last(O->b[from])->op == tgOp_Jump;
		i32 def = in_place ? 2*from : 2*h - 1;
		i32 cap = tg_is_arm64(p->m) ? 12 : 6;
		M.moved.count = 0;
		for (i32 i = h; i < h + l->count; i++) {
			bool always = true;
			for (i32 k = O->pred_start[h]; k < O->pred_start[h+1] && always; k++) {
				i32 x = O->preds[k];
				if (x >= h && x < h + l->count) always = tg__opt_dom(O, i, x);
			}
			if (!always) continue;
			if (i != h && M.pre[i] != NULL) tg__opt_move_block(&M, M.pre[i], def, &cap);
			tg__opt_move_block(&M, O->b[i], def, &cap);
		}
		if (M.moved.count == 0) continue;
		if (in_place) {
			tgBlock *b = O->b[from];
			tgInstr jump = tg_array_pop(&b->instrs);
			tg_array_add_elems(&b->instrs, M.moved.data, M.moved.count);
			tg_array_add(&b->instrs, jump);
			continue;
		}
		tgBlock *b = tg_new_block(p);
		b->placed = true;
		b->debug_scope = O->b[h]->debug_scope;
		tg_array_add_elems(&b->instrs, M.moved.data, M.moved.count);
		tgInstr jump;
		tg__opt_set_jump(&jump, O->b[h]->index);
		tg_array_add(&b->instrs, jump);
		for (i32 k = O->pred_start[h]; k < O->pred_start[h+1]; k++) {
			i32 x = O->preds[k];
			if (x >= h && x < h + l->count) continue;
			// the edge may come from a block made before another loop's head, but never from this one
			tgInstr *last = tg__opt_last(O->b[x]);
			if (last->imm == O->b[h]->index) last->imm = b->index;
			if (last->op == tgOp_Branch && last->c == (u32)O->b[h]->index) last->c = (u32)b->index;
		}
		M.pre[h] = b;
		made = true;
	}
	if (!made) return;
	tgBlockPtrArray order;
	tg_array_make_cap(O->a, &order, 0, O->bc + 16);
	for (i32 i = 0; i < O->bc; i++) {
		if (M.pre[i] != NULL) tg_array_add(&order, M.pre[i]);
		tg_array_add(&order, O->b[i]);
	}
	p->order = order;
}

////////////////////////////////////////////////////////////////
// The pipeline
////////////////////////////////////////////////////////////////

TG_INTERNAL void tg_opt_o2_proc(tgProc *p) {
	if (p->naked || p->order.count == 0) return;
	// after a second return from setjmp the locals must be as they were at the longjmp
	for (isize i = 0; i < p->calls.count; i++) if (p->calls.data[i].returns_twice) return;
	tg__opt_switches(p);
	if (p->order.count > TG_OPT_MAX_BLOCKS) return;
	tgOpt O;
	memset(&O, 0, sizeof(O));
	O.p = p;
	O.a = tg_proc_arena(p);
	O.out.arena = O.a;
	tg_array_reserve(&O.out, 64);
	tg__opt_cfg(&O);
	if (!tg__opt_verify(&O)) return;
	tg__opt_commit(&O);
	if (tg__opt_simplify_cfg(&O)) {
		tg__opt_cfg(&O);
		tg__opt_commit(&O);
	}
	tg__opt_scan_locals(&O);
	if (tg__opt_split_aggregates(&O)) tg__opt_scan_locals(&O);
	tg__opt_build_in_place(&O);
	// a folded branch drops a path, and what it wrote no longer hides a value
	for (i32 round = 0; round < 3; round++) {
		bool folded = tg__opt_reuse_values(&O);
		if (folded) {
			tg__opt_simplify_cfg(&O);
			tg__opt_cfg(&O);
			tg__opt_commit(&O);
		}
		tg__opt_scan_locals(&O);
		if (!folded) break;
	}
	tg__opt_move_invariants(&O);
}
