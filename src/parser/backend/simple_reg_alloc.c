/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "cmd.h"
#include "ir.h"
#include "lsra.h"
#include "mm.h"

/* codegen: simple register allocation for the debug profile */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Allocate one dedicated register per value, never reused over the function:
 * params first (slots 0..n-1, the calling convention), then every value-producing
 * insn in layout order. The fixedslot insns get the call-area slots with the same
 * formulas as LSRA (klr_fixedslot_alloc). This keeps a stable local-name -> slot
 * mapping for the debugger, at the cost of more registers.
 */
static void klr_simple_alloc_registers(KlrFunc *func)
{
    int num_regs = 0;

    /* parameters occupy the first slots */
    KlrParam **param;
    vector_foreach_ptr(param, &func->params) {
        (*param)->vreg = num_regs++;
    }

    /* one dedicated register per value-producing insn, no reuse */
    KlrBasicBlock *bb;
    KlrInsn *insn;
    basic_block_foreach(bb, func) {
        insn_foreach(insn, bb) {
            if (insn->fixedslot) continue;
            if (!ir_has_value(insn)) continue;
            insn->vreg = num_regs++;
        }
    }

    func->nlocals = num_regs;

    /* the fixedslot insns get call slots, not registers */
    basic_block_foreach(bb, func) {
        insn_foreach(insn, bb) {
            if (!insn->fixedslot) continue;
            if (insn->fixedslot == 1) {
                insn->vreg = func->nlocals + insn->slotindex;
            } else {
                ASSERT(insn->fixedslot == 2);
                insn->vreg = insn->slotindex;
            }
        }
    }

    /* a register operand is encoded in 8 bits */
    int nregs = func->nlocals + func->max_call_args;
    if (nregs > MAX_REGS) {
        KlrKlass *kls = func->klass;
        const char *kls_name = "";
        const char *sep = "";
        if (kls) {
            kls_name = kls->name;
            sep = "::";
        }
        printf("%sfunction '%s%s%s' needs %d registers (%d locals + %d call args), "
               "more than %d (simple RA does not reuse registers)\n",
               kl_error_prefix(), kls_name, sep, func->name, nregs, func->nlocals,
               func->max_call_args, MAX_REGS);
        func->module->errors++;
    }

    if (dump_vreg_enabled()) {
        printf("[simple RA: %s, registers: %d + %d]\n", func->name, func->nlocals,
               func->max_call_args);
        vector_foreach_ptr(param, &func->params) {
            printf("  [R%d] param ", (*param)->vreg);
            klr_print_value_name((KlrValue *)(*param), stdout);
            printf("\n");
        }
        basic_block_foreach(bb, func) {
            insn_foreach(insn, bb) {
                if (!ir_has_value(insn)) continue;
                printf("  [R%d] ", insn->vreg);
                klr_print_value_name((KlrValue *)insn, stdout);
                printf("\n");
            }
        }
    }
}

static void _do_simple_ra(KlrFunc *fn)
{
    klr_build_rpo(fn);

    // for simplicity, here add a return at the end of __init__ function
    if (str_equal(fn->name, "__init__")) {
        KlrBasicBlock *last = last_basic_block(fn);
        klr_add_last_return(last);
    }

    klr_simple_alloc_registers(fn);
}

void kl_do_simple_ra(KlrModule *m)
{
    if (!m || m->errors > 0) return;

    KlrFunc *fn;
    func_foreach(fn, m) {
        _do_simple_ra(fn);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            _do_simple_ra(fn);
        }
    }
}

#ifdef __cplusplus
}
#endif
