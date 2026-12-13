/* Emits add.o with `int64_t add(int64_t a, int64_t b)`; add_main.c calls it.
 *
 *   cc -std=c99 -Iinclude examples/add.c src/tinygen.c -o add_gen
 *   ./add_gen add.o
 *   cc examples/add_main.c add.o -o add && ./add
 */
#include "tinygen.h"
#include <stdio.h>

int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : "add.o";
    tyg_module *m = tyg_module_new(tyg_host_target(), "add.c");

    const tyg_type *i64 = tyg_type_scalar(m, TYG_I64);
    const tyg_type *params[2] = {i64, i64};
    tyg_sig *sig = tyg_sig_new(m, i64, params, 2, 0);
    tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "add", TYG_SYM_FUNC | TYG_SYM_GLOBAL), sig);
    tyg_ret(p, tyg_bin(p, TYG_ADD, tyg_param(p, 0), tyg_param(p, 1)));

    if (tyg_proc_end(p) != 0 || tyg_module_write(m, out) != 0) {
        fprintf(stderr, "%s\n", tyg_error(m));
        tyg_module_free(m);
        return 1;
    }
    tyg_module_free(m);
    return 0;
}
