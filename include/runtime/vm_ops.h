/* hot instructions */

/* Move & Load */

TARGET(OP_MOVE) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd] = regs[rs];
    DISPATCH();
}

TARGET(OP_LOAD_FUNC) {
    rd = I_VAL(inst, 16, 8);
    idx = I_VAL(inst, 0, 16);
#ifndef NDEBUG
    if (rd >= max_regs) {
        raise_exc_str("invalid function destination register");
        goto error;
    }
#endif
    if (idx >= vector_size(&m->funcs) || !ENTRY(idx)) {
        raise_exc_str("invalid function table index");
        goto error;
    }
    regs[rd] = obj_value(ENTRY(idx));
    DISPATCH();
}

TARGET(OP_LOAD_INT_IMM) {
    rd = I_VAL(inst, 16, 8);
    int ti = I_VAL(inst, 12, 4);
    imm = ((int)(inst << 20)) >> 20;

    CHECK_REG_ID(rd);
    ASSERT(is_int_tag(ti));

    regs[rd].tag = ti;
    regs[rd].ival = imm;
    DISPATCH();
}

TARGET(OP_LOADK) {
    rd = I_VAL(inst, 16, 8);
    idx = I_VAL(inst, 0, 16);

    CHECK_REG_ID(rd);

    TValue *val = CP(idx);
    regs[rd].tag = val->tag;
    regs[rd].ival = val->ival;
    DISPATCH();
}

/* Int Arithmetic */

TARGET(OP_INT_ADD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival + regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_ADD_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival + imm;
    regs[rd].tag = TAG_INT64;
    DISPATCH();
}

TARGET(OP_UINT_ADD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival + regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_ADD_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival + (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;
    DISPATCH();
}

TARGET(OP_INT_SUB) {
    // signed/unsigned both are the same sub operation
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival - regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_SUB_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival - imm;
    regs[rd].tag = TAG_INT64;
    DISPATCH();
}

TARGET(OP_UINT_SUB) {
    // signed/unsigned both are the same sub operation
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival - regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_SUB_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival - (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;
    DISPATCH();
}

/* Branching */

TARGET(OP_JMP) {
    off = I_SVAL(inst, 0, 16);
    JUMP_TO(off);
    DISPATCH();
}

TARGET(OP_JMP_INT_LE_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if (regs[rs].ival <= imm) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_GT_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if (regs[rs].ival > imm) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_LT_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if (regs[rs].ival < imm) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_GE_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if (regs[rs].ival >= imm) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_LE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rs].ival <= regs[rt].ival) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_GT) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rs].ival > regs[rt].ival) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_LT) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rs].ival < regs[rt].ival) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_GE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rs].ival >= regs[rt].ival) {
        JUMP_TO(off);
    }
    DISPATCH();
}

/* Return */

TARGET(OP_RET) {
    rs = I_VAL(inst, 0, 12);
    CHECK_REG_ID(rs);
    result = regs[rs];
    goto done;
}

TARGET(OP_RET_VOID) {
    result = nil_value;
    goto done;
}

TARGET(OP_RET_INT_IMM) {
    int ti = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 0, 16);

    ASSERT(is_int_tag(ti));

    result.ival = imm;
    result.tag = ti;
    goto done;
}

/* warm instructions */

/* Int Logical Branches */

TARGET(OP_JMP_INT_EQ_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if (regs[rs].ival == imm) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_NE_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_SVAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if (regs[rs].ival != imm) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_EQ) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rs].ival == regs[rt].ival) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_INT_NE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rs].ival != regs[rt].ival) {
        JUMP_TO(off);
    }
    DISPATCH();
}

/* Ref Logical Branches */

TARGET(OP_JMP_REF_EQ_NULL) {
    rs = I_VAL(inst, 16, 8);
    off = I_SVAL(inst, 0, 16);

    CHECK_REG_ID(rs);

    if (is_nil(&regs[rs])) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_REF_NE_NULL) {
    rs = I_VAL(inst, 16, 8);
    off = I_SVAL(inst, 0, 16);

    CHECK_REG_ID(rs);

    if (!is_nil(&regs[rs])) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_REF_NE_NULL) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd] = is_nil(regs + rs) ? bool_value(0) : bool_value(1);
    DISPATCH();
}

TARGET(OP_REF_EQ_NULL) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd] = is_nil(regs + rs) ? bool_value(1) : bool_value(0);
    DISPATCH();
}

TARGET(OP_REF_EQ) {
    OP_NYI(OP_REF_EQ);
}

TARGET(OP_REF_NE) {
    OP_NYI(OP_REF_NE);
}

/* Calls */

TARGET(OP_CALL) {
    int flg = I_VAL(inst, 20, 4);
    rd = I_VAL(inst, 8, 12);
    imm = I_VAL(inst, 0, 8);

    SAVE_PC();

    Object *fn;

    if (__builtin_expect(flg == 1, 0)) {
        uint32_t index = *pc++;
        TValue *callable = ks->stack_top;
        ASSERT(is_intf(callable));
        IntfTable *itab = callable->itab;
        ASSERT(index < itab->num_funcs);
        fn = itab->methods[index];
    } else if (__builtin_expect(flg == 2, 0)) {
        uint32_t callee_reg = *pc++;
#ifndef NDEBUG
        if (callee_reg >= max_regs) {
            raise_exc_str("invalid function callee register");
            goto error;
        }
#endif
        TValue *callee = regs + callee_reg;
        if (!is_ref(callee) || !callee->obj || (!IS_CODE(callee->obj) && !IS_CFUNC(callee->obj))) {
            raise_exc_str("function value is not callable");
            goto error;
        }
        fn = callee->obj;
    } else {
        int32_t local_index = *(int32_t *)pc++;
        ASSERT(local_index >= 0 && local_index < entry_size);
        fn = ENTRY(local_index);
    }

    ASSERT(fn != NULL);

    TValue ret;

    if (IS_CFUNC(fn)) {
        TValue *args = ks->stack_top;
        // ks->stack_top += imm;
        ret = kl_call_cfunc(fn, args, imm);
        // ks->stack_top -= imm;
    } else {
        ASSERT(IS_CODE(fn));
        ret = kl_call_code(fn, NULL, 0);
    }

    if (rd != 0xFFFu) {
        ASSERT(rd < max_regs);
        regs[rd] = ret;
    }

    if (is_error(&ret)) goto error;
    DISPATCH();
}

TARGET(OP_TAIL_CALL) {
    int flg = I_VAL(inst, 20, 4);
#ifndef NDEBUG
    rd = I_VAL(inst, 8, 12);
#endif
    ASSERT(rd == 0xFFFu); // tail call does not have return value

    if (flg == 0) {
        // self: the arguments are already in the parameters
        pc = codes + code->start_pc;
        if (jit_on && (osr_stub = jit_try_osr(cf, (uint32_t)code->start_pc))) goto osr_entry;
        goto main_loop;
    }

    // another function: flg = 8 | the flag of OP_CALL, followed by its payload
    imm = I_VAL(inst, 0, 8);
    SAVE_PC();

    Object *fn;
    TValue *args = ks->stack_top;
    ASSERT(args == regs + cf->nlocals);

    if ((flg & 7) == 1) {
        uint32_t index = *pc++;
        ASSERT(is_intf(args));
        IntfTable *itab = args->itab;
        ASSERT(index < itab->num_funcs);
        fn = itab->methods[index];
    } else if ((flg & 7) == 2) {
        uint32_t callee_reg = *pc++;
#ifndef NDEBUG
        if (callee_reg >= max_regs) {
            raise_exc_str("invalid function callee register");
            goto error;
        }
#endif
        TValue *callee = regs + callee_reg;
        if (!is_ref(callee) || !callee->obj || (!IS_CODE(callee->obj) && !IS_CFUNC(callee->obj))) {
            raise_exc_str("function value is not callable");
            goto error;
        }
        fn = callee->obj;
    } else {
        ASSERT((flg & 7) == 0);
        int32_t local_index = *(int32_t *)pc++;
        ASSERT(local_index >= 0 && local_index < entry_size);
        fn = ENTRY(local_index);
    }

    ASSERT(fn != NULL);

    if (IS_CFUNC(fn)) {
        // a native function has no frame to reuse: call it and return its result
        result = kl_call_cfunc(fn, args, imm);
        if (is_error(&result)) goto error;
        goto done;
    }

    ASSERT(IS_CODE(fn));
    CodeObject *callee_co = (CodeObject *)fn;
    if (!vm_frame_fits(ks, regs, callee_co)) {
        raise_exc_str("stack overflow");
        goto error;
    }

    // reuse this frame: the arguments become the callee's first locals
    memmove(regs, args, sizeof(TValue) * imm);

    // issue 158: a larger callee moves the scan bound up past the old frame
    vm_clear_grown(regs + cf->nlocals + cf->code->max_call_args,
                   regs + callee_co->nlocals + callee_co->max_call_args);

    Object *old_module = cf->module;
    cf->code = callee_co;
    Object *owner = callee_co->owner;
    cf->module = IS_MODULE(owner) ? owner : ((TypeObject *)owner)->module;
    cf->nlocals = callee_co->nlocals;
    cf->tailcalls++;
    ks->stack_top = regs + cf->nlocals;
    ASSERT(ks->stack_top <= ks->stack_base + ks->stack_size);

    jit_count_call(callee_co);

    while (callee_co->jit && jit_params_ok(regs, imm)) {
        // the frame is linked already; an error has been traced by the helper
        callee_co->jit->fn(regs, &result, ks);
        // direct self calls in native code leave stack_top behind
        ks->stack_top = regs + cf->nlocals;
        if (result.tag != JIT_TAG_TAILCALL) goto done;
        // the native code tail-called another function: the frame now runs it
        callee_co = cf->code;
        imm = (int)result.ival;
        if (!callee_co->jit || !jit_params_ok(regs, imm)) goto ext_tailcall;
    }

    if (cf->module != old_module) goto ext_tailcall;
    goto local_tailcall;
}

TARGET(OP_SET_FIELD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    off = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    Object *obj = to_obj(regs + rd);
    InstObject *inst_obj = (InstObject *)obj;
    ASSERT(off < NR_FIELDS(inst_obj));
    /*
     * CMS step 2.2: store + barrier record, no safepoint in between.
     * The instance is the scan unit (blk argument).
     */
    gc_wb_store(inst_obj, &inst_obj->fields[off], regs[rs]);
    DISPATCH();
}

TARGET(OP_GET_FIELD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    off = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    Object *obj = to_obj(regs + rs);
    InstObject *inst_obj = (InstObject *)obj;
    ASSERT(off < NR_FIELDS(inst_obj));
    regs[rd] = inst_obj->fields[off];
    DISPATCH();
}

TARGET(OP_NEW) {
    rd = I_VAL(inst, 16, 8);
    idx = I_VAL(inst, 0, 16);

    CHECK_REG_ID(rd);
    CHECK_TYPE_INDEX(idx);

    TypeObject *tp = TYPE(idx);
    Object *obj = kl_new_instance(tp);
    regs[rd] = obj_value(obj);
    DISPATCH();
}

TARGET(OP_LOAD_TYPE) {
    rd = I_VAL(inst, 16, 8);
    idx = I_VAL(inst, 0, 16);

    CHECK_REG_ID(rd);
    CHECK_TYPE_INDEX(idx);

    regs[rd] = obj_value((Object *)TYPE(idx));
    DISPATCH();
}

TARGET(OP_BUILD_TUPLE) {
    rd = I_VAL(inst, 12, 12);
    imm = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);

    Object *obj = kl_new_tuple(ks->stack_top, imm);
    if (rd != 0xFFFu) regs[rd] = obj_value(obj);
    DISPATCH();
}

TARGET(OP_MOVE_TRUE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    if (regs[rs].ival) {
        regs[rd] = regs[rt];
    }
    DISPATCH();
}

/* Comparisons */

TARGET(OP_INT_EQ) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = (regs[rs].ival == regs[rt].ival);
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_EQ_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (regs[rs].ival == imm);
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_UINT_EQ_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = ((uint64_t)regs[rs].ival == (uint64_t)imm);
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_NE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = (regs[rs].ival != regs[rt].ival);
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_NE_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival != imm;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_UINT_NE_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = ((uint64_t)regs[rs].ival != (uint64_t)imm);
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_LT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival < regs[rt].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_LT_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival < imm;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_LE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival <= regs[rt].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_LE_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival <= imm;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_GT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival > regs[rt].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_GT_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival > imm;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_GE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = regs[rs].ival >= regs[rt].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_INT_GE_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival >= imm;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

/* Bitwise & Logic */

TARGET(OP_INT_AND) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival & regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_AND_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival & imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_UINT_AND) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival & regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_AND_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = (uint64_t)regs[rs].ival & (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_INT_OR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival | regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_OR_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival | imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_UINT_OR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival | regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_OR_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = (uint64_t)regs[rs].ival | (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_INT_XOR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival ^ regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_XOR_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival ^ imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_UINT_XOR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival ^ regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_XOR_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = (uint64_t)regs[rs].ival ^ (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_INT_SHL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    if (!kl_check_shift_count(regs + rt)) {
        SAVE_PC();
        goto error;
    }

    regs[rd].ival = (uint64_t)regs[rs].ival << regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_SHL_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival << imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_UINT_SHL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    if (!kl_check_shift_count(regs + rt)) {
        SAVE_PC();
        goto error;
    }

    regs[rd].ival = (uint64_t)regs[rs].ival << regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_SHL_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = (uint64_t)regs[rs].ival << (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_INT_SHR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    if (!kl_check_shift_count(regs + rt)) {
        SAVE_PC();
        goto error;
    }

    regs[rd].ival = regs[rs].ival >> regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_SHR_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival >> imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_LAND) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    ASSERT(regs[rs].tag == TAG_BOOL);
    ASSERT(regs[rt].tag == TAG_BOOL);

    regs[rd].ival = regs[rs].ival && regs[rt].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_LOR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    ASSERT(regs[rs].tag == TAG_BOOL);
    ASSERT(regs[rt].tag == TAG_BOOL);

    regs[rd].ival = regs[rs].ival || regs[rt].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_LNOT) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    ASSERT(regs[rs].tag == TAG_BOOL);

    regs[rd].ival = !regs[rs].ival;
    regs[rd].tag = TAG_BOOL;
    DISPATCH();
}

TARGET(OP_JMP_TRUE) {
    rs = I_VAL(inst, 16, 8);
    off = I_SVAL(inst, 0, 16);

    CHECK_REG_ID(rs);
    int v = to_raw_bool(regs + rs);

    if (v != 0) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_FALSE) {
    rs = I_VAL(inst, 16, 8);
    off = I_SVAL(inst, 0, 16);

    CHECK_REG_ID(rs);
    int v = to_raw_bool(regs + rs);

    if (v == 0) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_NIL_CHECK) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    SAVE_PC();

    if (is_nil(regs + rs)) {
        raise_exc_str("forced unwrap (`!`) of a nil value");
        goto error;
    }

    if (rd != rs) {
        regs[rd] = regs[rs];
    }

    DISPATCH();
}

/* Complex Int Arithmetic */

TARGET(OP_INT_MUL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival * regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_MUL_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival * imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_UINT_MUL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    regs[rd].ival = regs[rs].ival * regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_MUL_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = (uint64_t)regs[rs].ival * (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_INT_DIV) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    if (regs[rt].ival == 0) {
        SAVE_PC();
        raise_exc_str("division by zero");
        goto error;
    }

    // INT64_MIN / -1 overflows and traps in C: it wraps to INT64_MIN, like '-' does
    if (regs[rt].ival == -1)
        regs[rd].ival = (int64_t)(0 - (uint64_t)regs[rs].ival);
    else
        regs[rd].ival = regs[rs].ival / regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_DIV_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd].ival = regs[rs].ival / imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_MOD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    if (regs[rt].ival == 0) {
        SAVE_PC();
        raise_exc_str("division by zero");
        goto error;
    }

    // INT64_MIN % -1 traps in C too
    if (regs[rt].ival == -1)
        regs[rd].ival = 0;
    else
        regs[rd].ival = regs[rs].ival % regs[rt].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_INT_MOD_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = regs[rs].ival % imm;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_PRINT) {
    imm = I_VAL(inst, 0, 8);

    TValue *args = ks->stack_top;
    SAVE_PC();
    TValue ret = do_print(args, imm);
    if (is_error(&ret)) goto error;
    DISPATCH();
}

TARGET(OP_STR) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    regs[rd] = obj_value(kl_to_str(regs + rs));

    DISPATCH();
}

/* Number Operations */

TARGET(OP_NUM_EQ) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    TValue *v1 = regs + rs;
    TValue *v2 = regs + rt;
    TValue ret;

    if (is_int(v1) && is_int(v2)) {
        // int64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->ival == v2->ival);
    } else if (is_float(v1) && is_float(v2)) {
        // float64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->fval == v2->fval);
    } else if (is_uint(v1) && is_uint(v2)) {
        // uint64/32/16/8 doesn't have cmp function
        ret = bool_value((uint64_t)v1->ival == (uint64_t)v2->ival);
    } else if (is_bool(v1) && is_bool(v2)) {
        // bool doesn't have cmp function
        ret = bool_value(v1->ival == v2->ival);
    } else {
        SAVE_PC();
        ret = kl_call_eq(regs + rs, regs + rt);
        if (is_error(&ret)) goto error;
    }

    regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_NUM_NE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    TValue *v1 = regs + rs;
    TValue *v2 = regs + rt;
    TValue ret;

    if (is_int(v1) && is_int(v2)) {
        // int64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->ival != v2->ival);
    } else if (is_float(v1) && is_float(v2)) {
        // float64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->fval != v2->fval);
    } else if (is_uint(v1) && is_uint(v2)) {
        // uint64/32/16/8 doesn't have cmp function
        ret = bool_value((uint64_t)v1->ival != (uint64_t)v2->ival);
    } else if (is_bool(v1) && is_bool(v2)) {
        // bool doesn't have cmp function
        ret = bool_value(v1->ival != v2->ival);
    } else {
        SAVE_PC();
        ret = kl_call_ne(regs + rs, regs + rt);
        if (is_error(&ret)) goto error;
    }

    regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_NUM_LT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    TValue *v1 = regs + rs;
    TValue *v2 = regs + rt;
    TValue ret;

    if (is_int(v1) && is_int(v2)) {
        // int64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->ival < v2->ival);
    } else if (is_float(v1) && is_float(v2)) {
        // float64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->fval < v2->fval);
    } else if (is_uint(v1) && is_uint(v2)) {
        // uint64/32/16/8 doesn't have cmp function
        ret = bool_value((uint64_t)v1->ival < (uint64_t)v2->ival);
    } else {
        SAVE_PC();
        ret = kl_call_lt(regs + rs, regs + rt);
        if (is_error(&ret)) goto error;
    }

    regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_NUM_LE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    TValue *v1 = regs + rs;
    TValue *v2 = regs + rt;
    TValue ret;

    if (is_int(v1) && is_int(v2)) {
        // int64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->ival <= v2->ival);
    } else if (is_float(v1) && is_float(v2)) {
        // float64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->fval <= v2->fval);
    } else if (is_uint(v1) && is_uint(v2)) {
        // uint64/32/16/8 doesn't have cmp function
        ret = bool_value((uint64_t)v1->ival <= (uint64_t)v2->ival);
    } else {
        SAVE_PC();
        ret = kl_call_le(regs + rs, regs + rt);
        if (is_error(&ret)) goto error;
    }

    regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_NUM_GT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    TValue *v1 = regs + rs;
    TValue *v2 = regs + rt;
    TValue ret;

    if (is_int(v1) && is_int(v2)) {
        // int64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->ival > v2->ival);
    } else if (is_float(v1) && is_float(v2)) {
        // float64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->fval > v2->fval);
    } else if (is_uint(v1) && is_uint(v2)) {
        // uint64/32/16/8 doesn't have cmp function
        ret = bool_value((uint64_t)v1->ival > (uint64_t)v2->ival);
    } else {
        SAVE_PC();
        ret = kl_call_gt(regs + rs, regs + rt);
        if (is_error(&ret)) goto error;
    }

    regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_NUM_GE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    TValue *v1 = regs + rs;
    TValue *v2 = regs + rt;
    TValue ret;

    if (is_int(v1) && is_int(v2)) {
        // int64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->ival >= v2->ival);
    } else if (is_float(v1) && is_float(v2)) {
        // float64/32/16/8 doesn't have cmp function
        ret = bool_value(v1->fval >= v2->fval);
    } else if (is_uint(v1) && is_uint(v2)) {
        // uint64/32/16/8 doesn't have cmp function
        ret = bool_value((uint64_t)v1->ival >= (uint64_t)v2->ival);
    } else {
        SAVE_PC();
        ret = kl_call_ge(regs + rs, regs + rt);
        if (is_error(&ret)) goto error;
    }

    regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_NUM_ADD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_add(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_SUB) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_sub(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_MUL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_mul(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_DIV) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_div(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_MOD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_mod(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_AND) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_bit_and(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_OR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_bit_or(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_XOR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_bit_xor(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_SHL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_bit_lshift(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_SHR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_bit_rshift(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

/* Sequence&Map Operations */

TARGET(OP_SEQ_GET) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_get_item(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_SEQ_GET_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    TValue index = int64_value(imm);

    SAVE_PC();
    TValue ret = kl_call_get_item(regs + rs, &index);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_SEQ_SET) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_set_item(regs + rd, regs + rt, regs + rs);
    if (is_error(&ret)) goto error;

    DISPATCH();
}

TARGET(OP_SEQ_SET_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_SVAL(inst, 0, 8); // TODO: can be negative?

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    TValue index = int64_value(imm);

    SAVE_PC();
    TValue ret = kl_call_set_item(regs + rd, &index, regs + rs);
    if (is_error(&ret)) goto error;

    DISPATCH();
}

TARGET(OP_LEN) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rs);

    SAVE_PC();
    TValue ret = kl_call_len(regs + rs);
    if (is_error(&ret)) goto error;

    if (rd != 0xFFFu) regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_HASH) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rs);

    // the hash slot of the value's own type, also for an interface value
    SAVE_PC();
    unsigned int hash;
    TValue hr = kl_call_hash(regs + rs, &hash);
    if (is_error(&hr)) goto error;

    if (rd != 0xFFFu) regs[rd] = int64_value(hash);

    DISPATCH();
}

TARGET(OP_FMT) {
    rs = I_VAL(inst, 12, 12);
    rt = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    // the fmt slot of the value's own type, also for an interface value
    SAVE_PC();
    kl_call_fmt(regs + rs, (Formatter *)to_obj(regs + rt));
    if (ks->exc) goto error;

    DISPATCH();
}

TARGET(OP_CONTAINS) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_contains(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    if (rd != 0xFFu) regs[rd] = ret;

    DISPATCH();
}

TARGET(OP_SEQ_GET_SLICE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_get_slice(regs + rs, regs + rt);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_SEQ_SET_SLICE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);

    SAVE_PC();
    TValue ret = kl_call_set_slice(regs + rd, regs + rt, regs + rs);
    if (is_error(&ret)) goto error;

    DISPATCH();
}

/*
 * Float Basic
 *
 * An operand can also be an intf value wrapping a float: a primitive returned by an erased
 * generic call comes back that way (its tag slot holds the itable, the itable's 'tp' is the
 * concrete float type), e.g. 'max(float16, float16)' has no float16 specialization. The payload
 * of both forms sits in the same slot, so the ops read 'fval' directly and the shape of the
 * operands is only checked by 'is_float_value' in the assertion (compiled out in release builds).
 */

TARGET(OP_FLOAT_ADD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].fval = regs[rs].fval + regs[rt].fval;
    regs[rd].tag = TAG_FLOAT64;

    DISPATCH();
}

TARGET(OP_FLOAT_SUB) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].fval = regs[rs].fval - regs[rt].fval;
    regs[rd].tag = TAG_FLOAT64;
    DISPATCH();
}

TARGET(OP_FLOAT_MUL) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].fval = regs[rs].fval * regs[rt].fval;
    regs[rd].tag = TAG_FLOAT64;

    DISPATCH();
}

TARGET(OP_JMP_FLOAT_EQ) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    if (regs[rs].fval == regs[rt].fval) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_FLOAT_NE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    if (regs[rs].fval != regs[rt].fval) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_FLOAT_LT) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    if (regs[rs].fval < regs[rt].fval) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_FLOAT_LE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    if (regs[rs].fval <= regs[rt].fval) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_FLOAT_GT) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    if (regs[rs].fval > regs[rt].fval) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_JMP_FLOAT_GE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    if (regs[rs].fval >= regs[rt].fval) {
        JUMP_TO(off);
    }
    DISPATCH();
}

TARGET(OP_MAKE_INTF) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    idx = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    TypeObject *tp = kl_typeof(regs + rs);
    IntfTable *itab = vector_get_ptr(&tp->itables, idx);
    TValue v = regs[rs];
    v.itab = itab;
    regs[rd] = v;

    DISPATCH();
}

TARGET(OP_UPCAST_INTF) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    idx = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    TValue v = regs[rs];
    ASSERT(is_intf(&v));
    IntfTable *itab = v.itab;
    ASSERT(idx < itab->num_parents);
    v.itab = itab->parents[idx];
    regs[rd] = v;

    DISPATCH();
}

/*
 * Issue #26: box a bare object into the trait interface named by const_pool[idx].
 * Emitted on the return path of an erased generic body, where the concrete class is
 * unknown at compile time, so the itable has to be resolved by name at run time.
 *
 * tp->itables lists every trait the class implements, inherited ones included, so a
 * single scan also covers an upcast to a parent trait. A value that already carries
 * an itab is handled too: kl_typeof() returns itab->tp (the class), so the lookup
 * starts from the same table list.
 */
TARGET(OP_DYNAMIC_CAST) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    idx = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    Object *sobj = to_obj(CP(idx));
    ASSERT(IS_STR(sobj));
    char *name = STR_BUF(sobj);
    size_t name_len = STR_LEN(sobj);

    TValue v = regs[rs];
    TypeObject *tp = kl_typeof(&v);
    ASSERT(tp);

    IntfTable *itab = kl_tp_find_itab(tp, name, name_len);

    if (!itab) {
        SAVE_PC();
        raise_exc_fmt("type '%s' does not implement trait '%.*s'", tp->name, (int)name_len, name);
        goto error;
    }

    v.itab = itab;
    regs[rd] = v;

    DISPATCH();
}

/* cold instructions */

/* Unsigned Ops */

TARGET(OP_LOAD_UINT_IMM) {
    rd = I_VAL(inst, 16, 8);
    int ti = I_VAL(inst, 12, 4);
    imm = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    ASSERT(is_uint_tag(ti));

    regs[rd].tag = ti;
    regs[rd].ival = imm;
    DISPATCH();
}

TARGET(OP_RET_UINT_IMM) {
    int ti = I_VAL(inst, 16, 8);
    imm = I_VAL(inst, 0, 16);

    ASSERT(is_uint_tag(ti));

    result.ival = imm;
    result.tag = ti;
    goto done;
}

TARGET(OP_UINT_DIV) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rt].ival == 0) {
        SAVE_PC();
        raise_exc_str("division by zero");
        goto error;
    }

    regs[rd].ival = (uint64_t)regs[rs].ival / (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_DIV_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival / (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_MOD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (regs[rt].ival == 0) {
        SAVE_PC();
        raise_exc_str("division by zero");
        goto error;
    }

    regs[rd].ival = (uint64_t)regs[rs].ival % (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_MOD_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival % (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_SHR) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if (!kl_check_shift_count(regs + rt)) {
        SAVE_PC();
        goto error;
    }

    regs[rd].ival = (uint64_t)regs[rs].ival >> (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_SHR_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival >> (uint64_t)imm;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_UINT_LT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = (uint64_t)regs[rs].ival < (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_LT_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival < (uint64_t)imm;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_LE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = (uint64_t)regs[rs].ival <= (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_LE_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival <= (uint64_t)imm;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_GT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = (uint64_t)regs[rs].ival > (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_GT_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival > (uint64_t)imm;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_GE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    regs[rd].ival = (uint64_t)regs[rs].ival >= (uint64_t)regs[rt].ival;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_UINT_GE_IMM) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    imm = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = (uint64_t)regs[rs].ival >= (uint64_t)imm;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_JMP_UINT_LT) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if ((uint64_t)regs[rs].ival < (uint64_t)regs[rt].ival) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_LT_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if ((uint64_t)regs[rs].ival < (uint64_t)imm) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_LE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if ((uint64_t)regs[rs].ival <= (uint64_t)regs[rt].ival) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_LE_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if ((uint64_t)regs[rs].ival <= (uint64_t)imm) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_GT) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if ((uint64_t)regs[rs].ival > (uint64_t)regs[rt].ival) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_GT_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if ((uint64_t)regs[rs].ival > (uint64_t)imm) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_GE) {
    rs = I_VAL(inst, 16, 8);
    rt = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_int_uint(regs + rs));
    ASSERT(is_int_uint(regs + rt));

    if ((uint64_t)regs[rs].ival >= (uint64_t)regs[rt].ival) {
        JUMP_TO(off);
    }

    DISPATCH();
}

TARGET(OP_JMP_UINT_GE_IMM) {
    rs = I_VAL(inst, 16, 8);
    imm = I_VAL(inst, 8, 8);
    off = I_SVAL(inst, 0, 8);

    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    if ((uint64_t)regs[rs].ival >= (uint64_t)imm) {
        JUMP_TO(off);
    }

    DISPATCH();
}

/* global */
TARGET(OP_GLOBAL_SET) {
    rs = I_VAL(inst, 12, 12);
    idx = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rs);

    if (idx < m->num_globals) {
        ASSERT(idx < m->num_values);
        m->values[idx] = regs[rs];
    } else {
        Object *obj = vector_get(&m->globals, idx);
        ASSERT(obj && IS_GLOBAL(obj));
        GlobalObject *gobj = (GlobalObject *)obj;
        int index = gobj->index;
        ModuleObject *ext = (ModuleObject *)gobj->module;
        ASSERT(index < ext->num_values);
        ext->values[index] = regs[rs];
    }

    DISPATCH();
}

TARGET(OP_GLOBAL_GET) {
    rs = I_VAL(inst, 12, 12);
    idx = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rs);

    if (idx < m->num_globals) {
        ASSERT(idx < m->num_values);
        regs[rs] = m->values[idx];
    } else {
        Object *obj = vector_get(&m->globals, idx);
        ASSERT(obj && IS_GLOBAL(obj));
        GlobalObject *gobj = (GlobalObject *)obj;
        int index = gobj->index;
        ModuleObject *ext = (ModuleObject *)gobj->module;
        ASSERT(index < ext->num_values);
        regs[rs] = ext->values[index];
    }

    DISPATCH();
}

/* IS & AS */
TARGET(OP_IS) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    idx = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    TypeObject *dst_tp = TYPE(idx);
    TypeObject *src_tp = kl_typeof(regs + rs);
    ASSERT(src_tp && dst_tp);

    regs[rd].ival = (src_tp == dst_tp);
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_AS) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    idx = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    TypeObject *dst_tp = TYPE(idx);
    TypeObject *src_tp = kl_typeof(regs + rs);
    ASSERT(src_tp && dst_tp);

    if (src_tp == dst_tp) {
        regs[rd] = regs[rs];
    } else {
        regs[rd].ival = 0; // nil
        regs[rd].tag = TAG_NIL;
    }

    DISPATCH();
}

/* Float Complex */

TARGET(OP_FLOAT_DIV) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].fval = regs[rs].fval / regs[rt].fval;
    regs[rd].tag = TAG_FLOAT64;

    DISPATCH();
}

TARGET(OP_FLOAT_MOD) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].fval = fmod(regs[rs].fval, regs[rt].fval);
    regs[rd].tag = TAG_FLOAT64;

    DISPATCH();
}

TARGET(OP_FLOAT_EQ) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].ival = regs[rs].fval == regs[rt].fval;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_FLOAT_NE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].ival = regs[rs].fval != regs[rt].fval;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_FLOAT_LT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].ival = regs[rs].fval < regs[rt].fval;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_FLOAT_LE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].ival = regs[rs].fval <= regs[rt].fval;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_FLOAT_GT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].ival = regs[rs].fval > regs[rt].fval;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

TARGET(OP_FLOAT_GE) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    rt = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    CHECK_REG_ID(rt);
    ASSERT(is_float_value(regs + rs) && is_float_value(regs + rt));

    regs[rd].ival = regs[rs].fval >= regs[rt].fval;
    regs[rd].tag = TAG_BOOL;

    DISPATCH();
}

/* miscellaneous instructions */

TARGET(OP_INT_NOT) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    /*
     * a widened narrow operand keeps its own tag (a uint8 cast to int64 still
     * carries a uint tag), so check the shape, not the signedness
     */
    ASSERT(is_int_uint(regs + rs));

    /*
     * '~' on a signed operand is int64 (number.kl); a uint64 operand takes
     * OP_UINT_NOT, so the result tag is fixed by the opcode (DESIGN §5.3)
     */
    regs[rd].ival = ~regs[rs].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_UINT_NOT) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    ASSERT(is_int_uint(regs + rs));

    /* '~' on a uint64 operand stays uint64 (number.kl '__bitnot__() uint64') */
    regs[rd].ival = ~regs[rs].ival;
    regs[rd].tag = TAG_UINT64;

    DISPATCH();
}

TARGET(OP_INT_NEG) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);
    ASSERT(is_int_uint(regs + rs));

    regs[rd].ival = -regs[rs].ival;
    regs[rd].tag = TAG_INT64;

    DISPATCH();
}

TARGET(OP_NUM_NEG) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    SAVE_PC();
    TValue ret = kl_call_neg(regs + rs);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_NUM_NOT) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    SAVE_PC();
    TValue ret = kl_call_bit_not(regs + rs);
    if (is_error(&ret)) goto error;

    regs[rd] = ret;
    DISPATCH();
}

TARGET(OP_FLOAT_NEG) {
    rd = I_VAL(inst, 12, 12);
    rs = I_VAL(inst, 0, 12);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    ASSERT(is_float_value(regs + rs));

    regs[rd].fval = -regs[rs].fval;
    regs[rd].tag = TAG_FLOAT64;

    DISPATCH();
}

TARGET(OP_LOAD_TAG) {
    rd = I_VAL(inst, 8, 12);
    int tag = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);

    regs[rd] = TAG_VALUE(tag);
    DISPATCH();
}

TARGET(OP_RET_TAG) {
    int tag = I_VAL(inst, 0, 8);
    result = TAG_VALUE(tag);
    goto done;
}

TARGET(OP_RET_CONST) {
    idx = I_VAL(inst, 0, 16);
    result = *CP(idx);
    goto done;
}

/* Type Conversion */

TARGET(OP_INT_CAST) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    int flag = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    int mode = flag & 0x3;
    int dst_ti = (flag >> 2) & 0x3F;

    do_int_cast(regs, rd, rs, mode, dst_ti);
    DISPATCH();
}

TARGET(OP_FLOAT_CAST) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    int flag = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    int mode = flag & 0x3;
    int dst_ti = (flag >> 2) & 0x3F;

    do_float_cast(regs, rd, rs, mode, dst_ti);
    DISPATCH();
}

TARGET(OP_FLOAT_TO_INT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    int flag = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    int mode = flag & 0x3;
    int dst_ti = (flag >> 2) & 0x3F;

    do_float_to_int(regs, rd, rs, mode, dst_ti);
    DISPATCH();
}

TARGET(OP_INT_TO_FLOAT) {
    rd = I_VAL(inst, 16, 8);
    rs = I_VAL(inst, 8, 8);
    int flag = I_VAL(inst, 0, 8);

    CHECK_REG_ID(rd);
    CHECK_REG_ID(rs);

    int mode = flag & 0x3;
    int dst_ti = (flag >> 2) & 0x3F;

    do_int_to_float(regs, rd, rs, mode, dst_ti);
    DISPATCH();
}

TARGET(OP_UNREACHABLE) {
    SAVE_PC();
    raise_exc_str("unreachable code executed");
    goto error;
}
