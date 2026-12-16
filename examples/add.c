/* Emits add.o with int64_t add(int64_t a, int64_t b), which add_main.c calls.
 * Run these shell commands from the repository root, with a GCC- or Clang-style toolchain
 * on a supported host.
 *
 *   cc -std=c99 -Iinclude examples/add.c src/tinygen.c -o add_gen &&
 *   ./add_gen add.o &&
 *   cc examples/add_main.c add.o -o add && ./add
 */
#include "tinygen.h"
#include <stdio.h>

static int fail(tyg_module *m) {
    const char *why = tyg_error(m);
    fprintf(stderr, "add: %s\n", why ? why : "a tinygen call failed");
    tyg_module_free(m);
    return 1;
}

int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : "add.o";
    tyg_module *m = tyg_module_new(tyg_host_target(), "add.c");
    if (m == NULL) { /* no module, so no tyg_error to ask */
        fprintf(stderr, "add: cannot create a module for the host target\n");
        return 1;
    }

    const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
    const tyg_type *params[2] = {i64, i64};
    tyg_sig *sig = tyg_sig_new(m, i64, params, 2, 0);
    tyg_sym add_sym = tyg_symbol(m, "add", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
    if (i64 == NULL || sig == NULL || add_sym == TYG_NO_SYM) return fail(m);
    tyg_proc *p = tyg_proc_begin(m, add_sym, sig);
    if (p == NULL) return fail(m);
    tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_param(p, 0), tyg_param(p, 1)));

    /* End closes the procedure even on failure. */
    if (tyg_proc_end(p) != 0 || tyg_module_write(m, out) != 0) return fail(m);
    tyg_module_free(m);
    return 0;
}
