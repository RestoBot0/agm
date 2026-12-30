/* A static host for typed programs: no loader, no shared libraries. The
 * compiler copies this executable and writes its code into the slot. */
#include "native_abi.h"
#include "agmtmc.h"

__asm__(".section .agmcode,\"ax\",@progbits\n"
        ".globl agm_code\n"
        "agm_code:\n"
        ".ascii \"AGMT-CODE-SLOT!!\"\n"
        ".skip 1048560\n"
        ".previous\n");
extern void agm_code(void);

/* the order is STUB_SYMS in native_fast.c */
#define F(x) ((void (*)(void))(x))
void (*const agm_tab[])(void) __attribute__((section(".agmtab"), used)) = {
    F(agm_rt_print), F(agm_rt_str_new), F(agm_rt_list_new), F(agm_rt_list_append),
    F(agm_release), F(agm_rt_set_path), F(agm_rt_exit), F(agm_rt_fail_arith),
    F(agm_rt_fail_msg), F(agm_rt_fail_at), F(agm_rt_upush), F(agm_rt_ubox),
    F(agm_rt_ufree), F(agm_rt_wstr), F(agm_rt_wint), F(agm_rt_wval),
    F(agm_rt_wsp), F(agm_rt_wnl)
};

int main(void) {
    agm_code();
    return 0;
}
