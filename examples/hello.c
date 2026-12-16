#include "tinygen.h"
#include <stdio.h>

static int fail(tyg_module *m) {
    const char *why = tyg_error(m);
    fprintf(stderr, "hello: %s\n", why ? why : "a tinygen call failed");
    tyg_module_free(m);
    return 1;
}

int main(void) {
    tyg_module *m = tyg_module_new(tyg_host_target(), "hello.c");
    if (m == NULL) { /* no module, so no tyg_error to ask */
        fprintf(stderr, "hello: cannot create a module for the host target\n");
        return 1;
    }

    /* static const char msg[] = "hello, world"; */
    static const char msg[] = "hello, world";
    tyg_sym msg_sym = tyg_symbol_local(m, "msg", 0);
    if (msg_sym == TYG_NO_SYM || tyg_data(m, msg_sym, TYG_SECTION_RODATA, msg, sizeof(msg), 1) != 0) {
        return fail(m);
    }

    /* extern int puts(const char *); */
    const tyg_type *i32 = tyg_type_scalar(m, TYG_I32);
    const tyg_type *ptr = tyg_type_ptr(m);
    tyg_sig *puts_sig = tyg_sig_new(m, i32, &ptr, 1, 0);
    tyg_sym puts_sym = tyg_symbol(m, "puts", TYG_SYM_FUNC | TYG_SYM_GLOBAL | TYG_SYM_FOREIGN);
    if (i32 == NULL || ptr == NULL || puts_sig == NULL || puts_sym == TYG_NO_SYM) return fail(m);

    /* int main(void) { puts(msg); return 0; } */
    tyg_sig *main_sig = tyg_sig_new(m, i32, NULL, 0, 0);
    tyg_sym main_sym = tyg_symbol(m, "main", TYG_SYM_FUNC | TYG_SYM_GLOBAL);
    if (main_sig == NULL || main_sym == TYG_NO_SYM) return fail(m);
    tyg_proc *p = tyg_proc_begin(m, main_sym, main_sig);
    if (p == NULL) return fail(m);
    tyg_arg arg = tyg_arg_val(tyg_addr_of(p, tyg_at_sym(msg_sym, 0)));
    tyg_call(p, puts_sig, tyg_direct(puts_sym), &arg, 1, NULL, NULL);
    tyg_ret(p, tyg_iconst(p, TYG_I32, 0));

    /* End closes the procedure even on failure. */
    if (tyg_proc_end(p) != 0 || tyg_module_write(m, "hello.o") != 0) return fail(m);
    tyg_module_free(m);
    return 0;
}
