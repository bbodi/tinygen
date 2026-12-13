#include "tinygen.h"
#include <stdio.h>

int main(void) {
    tyg_module *m = tyg_module_new(tyg_host_target(), "hello.c");

    /* static const char msg[] = "hello, world"; */
    static const char msg[] = "hello, world";
    tyg_sym msg_sym = tyg_symbol_local(m, "msg", 0);
    if (tyg_data(m, msg_sym, TYG_SECTION_RODATA, msg, sizeof(msg), 1) != 0) {
        fprintf(stderr, "%s\n", tyg_error(m));
        tyg_module_free(m);
        return 1;
    }

    /* extern int puts(const char *); */
    const tyg_type *i32 = tyg_type_scalar(m, TYG_I32);
    const tyg_type *ptr = tyg_type_ptr(m);
    tyg_sig *puts_sig = tyg_sig_new(m, i32, &ptr, 1, 0);
    tyg_sym puts_sym = tyg_symbol(m, "puts", TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);

    /* int main(void) { puts(msg); return 0; } */
    tyg_sig *main_sig = tyg_sig_new(m, i32, NULL, 0, 0);
    tyg_proc *p = tyg_proc_begin(m, tyg_symbol(m, "main", TYG_SYM_FUNC | TYG_SYM_GLOBAL), main_sig);
    tyg_arg arg = tyg_arg_val(tyg_addr_of(p, tyg_at_sym(msg_sym, 0)));
    tyg_call(p, puts_sig, tyg_direct(puts_sym), &arg, 1, NULL, NULL);
    tyg_ret(p, tyg_iconst(p, TYG_I32, 0));

    if (tyg_proc_end(p) != 0 || tyg_module_write(m, "hello.o") != 0) {
        fprintf(stderr, "%s\n", tyg_error(m));
        tyg_module_free(m);
        return 1;
    }
    tyg_module_free(m);
    return 0;
}
