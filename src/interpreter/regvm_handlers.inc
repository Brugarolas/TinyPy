/*
 * Register VM instruction handlers, shared by the three dispatch modes
 * (perf.h): switch, threaded (computed goto) and tail-call. regvm.c defines
 * the REG_* macros before including this file and undefines them after it.
 *
 *   REG_HANDLER_BEGIN(name)   opens the handler `name` (a function in tail-call mode)
 *   REG_HANDLES(opcode)       an opcode served by this handler (a `case` otherwise)
 *   REG_HANDLER_BODY          start of the body
 *   REG_LABEL(name)           a shared entry point, reached with REG_GOTO(name)
 *   REG_HANDLER_END           closes the handler
 *
 * A body ends every path with REG_DISPATCH_NEXT(), REG_FAIL(), REG_UNWIND(),
 * REG_GOTO() or a `return`: never with a bare `break`.
 */

REG_HANDLERS_DECLARE()

REG_HANDLER_BEGIN(NOP)
REG_HANDLES(RBC_NOP)
REG_HANDLER_BODY
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_MOVE_HANDLER(NAME)                                                              \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_MOVE)                                                                       \
REG_HANDLER_BODY                                                                            \
    R[A] = R[B]; REG_DISPATCH_NEXT();                                                       \
REG_HANDLER_END
REG_MOVE_HANDLER(MOVE)

REG_HANDLER_BEGIN(CHECK_BOUND)
REG_HANDLES(RBC_CHECK_BOUND)
REG_HANDLER_BODY
    if(TINYPY_CEVAL_UNLIKELY(py_isnil(&R[A]))) {
        py_Name name = REG_VARNAMES[A];
        UnboundLocalError(name);
        REG_FAIL();
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_LOAD_CONST_HANDLER(NAME)                                                        \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_LOAD_CONST)                                                                 \
REG_HANDLER_BODY                                                                            \
    R[A] = REG_CONSTS[RBC_BX(inst)]; REG_DISPATCH_NEXT();                                   \
REG_HANDLER_END
REG_LOAD_CONST_HANDLER(LOAD_CONST)

#define REG_LOAD_NONE_HANDLER(NAME)                                                         \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_LOAD_NONE)                                                                  \
REG_HANDLER_BODY                                                                            \
    py_newnone(&R[A]); REG_DISPATCH_NEXT();                                                 \
REG_HANDLER_END
REG_LOAD_NONE_HANDLER(LOAD_NONE)

REG_HANDLER_BEGIN(LOAD_NIL)
REG_HANDLES(RBC_LOAD_NIL)
REG_HANDLER_BODY
    py_newnil(&R[A]); REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_ELLIPSIS)
REG_HANDLES(RBC_LOAD_ELLIPSIS)
REG_HANDLER_BODY
    py_newellipsis(&R[A]); REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_BOOL)
REG_HANDLES(RBC_LOAD_BOOL)
REG_HANDLER_BODY
#if TINYPY_ENABLE_HIR && !TINYPY_ENABLE_WATCHDOG && \
    ((TINYPY_HIR_GLOBAL_EA && TINYPY_HIR_ADVANCED_EA && TINYPY_HIR_LOCAL_EA) || TINYPY_HIR_RANGE_VERSIONING)
    if(TINYPY_REGVM_UNLIKELY(B==RBC_BOOL_VIRTUAL_GUARD)) {
        /* True while this invocation never ran slow (traced). The
         * guard does not enter slow mode itself: like a backedge,
         * it leaves that to the next call, so a guarded region
         * without calls never sees a trace event (hir_sccp.inc).
         * C, when set, is a register + 1 that must hold a builtin
         * range iterator (versioned range loops, hir_version.h;
         * see RegVM__refresh_versioned). */
        py_newbool(&R[A], !slow_checks && (!C || (R[C - 1].type == tp_range_iterator &&
                                                 self->reg_versioned)));
    } else if(TINYPY_REGVM_UNLIKELY(B==RBC_BOOL_NUMERIC_GUARD)) {
        py_newbool(&R[A], R[C - 1].type == tp_int || R[C - 1].type == tp_float);
    } else if(TINYPY_REGVM_UNLIKELY(B>=RBC_BOOL_TUPLE_GUARD)) {
        py_newbool(&R[A], R[C - 1].type == tp_tuple &&
                              R[C - 1]._obj->slots == (int)(B - RBC_BOOL_TUPLE_GUARD + 1u));
    } else
#endif
    py_newbool(&R[A], B != 0);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_LOAD_I16_HANDLER(NAME)                                                          \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_LOAD_I16)                                                                   \
REG_HANDLER_BODY                                                                            \
    py_newint(&R[A], RBC_SBX(inst)); REG_DISPATCH_NEXT();                                   \
REG_HANDLER_END
REG_LOAD_I16_HANDLER(LOAD_I16)

REG_HANDLER_BEGIN(LOAD_NAME_INT)
REG_HANDLES(RBC_LOAD_NAME_INT)
REG_HANDLER_BODY
    {
    py_Name name = REG_NAMES[RBC_BX(inst)];
    py_newint(&R[A], (uintptr_t)name);
    REG_DISPATCH_NEXT();
}

/*
 * The superinstruction forms (_CALL_IC, _OP_IC, _BRANCH_IC, _OP,
 * _BRANCH) run as their base instruction here: executing the fused
 * part in reg_run made every instruction of the interpreter 10-15%
 * slower (its machine code doubled) and the fused pairs themselves
 * slower than two dispatches. RegCode::fusion still tells the JIT
 * which instructions it may group (native.c).
 */
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_GLOBAL)
REG_HANDLES(RBC_LOAD_GLOBAL)
REG_HANDLES(RBC_LOAD_GLOBAL_IC)
REG_HANDLES(RBC_LOAD_GLOBAL_CALL_IC)
REG_HANDLER_BODY
    if(!reg_exec_load_global(self, frame, rc, R, here, op, A, REG_NAMES[RBC_BX(inst)],
                             REG_PROFILING))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_NONLOCAL)
REG_HANDLES(RBC_LOAD_NONLOCAL)
REG_HANDLES(RBC_LOAD_NONLOCAL_IC)
REG_HANDLES(RBC_LOAD_NONLOCAL_CALL_IC)
REG_HANDLER_BODY
    if(!reg_exec_load_nonlocal(self, frame, rc, R, here, op, A, REG_NAMES[RBC_BX(inst)],
                               REG_CURRENT_FN == NULL || REG_CURRENT_FN->closure == NULL,
                               REG_PROFILING))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(MAKE_CELL)
REG_HANDLES(RBC_MAKE_CELL)
REG_HANDLER_BODY
    REG_SYNC_IP();
    py_newobject(py_retval(), tp_cell, 1, 0);
    py_setslot(py_retval(), 0, &R[A]);
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_DEREF)
REG_HANDLES(RBC_LOAD_DEREF)
REG_HANDLER_BODY
    {
    py_Ref value = py_getslot(&R[RBC_BX(inst)], 0);
    if(py_isnil(value)) {
        REG_SYNC_IP();
        UnboundLocalError(REG_VARNAMES[RBC_BX(inst)]);
        REG_FAIL();
    }
    R[A] = *value;
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_DEREF)
REG_HANDLES(RBC_STORE_DEREF)
REG_HANDLER_BODY
    py_setslot(&R[RBC_BX(inst)], 0, &R[A]);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_CLOSURE)
REG_HANDLES(RBC_STORE_CLOSURE)
REG_HANDLER_BODY
    {
    py_Ref target = Frame__getclosure(frame, REG_NAMES[RBC_BX(inst)]);
    assert(target != NULL);
    *target = R[A];
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(DELETE_DEREF)
REG_HANDLES(RBC_DELETE_DEREF)
REG_HANDLER_BODY
    {
    py_Ref value = py_getslot(&R[A], 0);
    if(py_isnil(value)) {
        REG_SYNC_IP();
        UnboundLocalError(REG_VARNAMES[A]);
        REG_FAIL();
    }
    py_newnil(value);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_FUNCTION)
REG_HANDLES(RBC_LOAD_FUNCTION)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    FuncDecl_ decl = REG_FUNC_DECLS[RBC_BX(inst)];
    bool selective = decl->code.source_words.length > 0 &&
        PyHirSource__header(&decl->code, decl->code.source_words.length - 1).opcode == OP_CAPTURE_SCOPE;
    if(TINYPY_REGVM_UNLIKELY(decl->nested && frame->is_locals_special)) {
        RuntimeError("cannot create closure from special locals");
        REG_FAIL();
    }
    Function* fn = py_newobject(&R[A], tp_function, 0, sizeof(Function));
    Function__ctor(fn, decl, frame->module, frame->globals);
    if(decl->nested && decl->captures.length) reg_capture(self, frame, &R[A], decl);
    /* Defined by the class body running in this frame: a method of that class. */
    if(self->curr_class != NULL && !selective && self->curr_class >= frame->p0 &&
       self->curr_class < (frame->storage_kind == FRAME_STORAGE_DETACHED ? Frame__detached_end(frame)
                                                                         : (const py_TValue*)frame_limit)) {
        fn = py_touserdata(&R[A]);
        fn->clazz = self->curr_class->_obj;
    }
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_ATTR)
REG_HANDLES(RBC_LOAD_ATTR)
REG_HANDLES(RBC_LOAD_ATTR_IC)
REG_HANDLES(RBC_LOAD_ATTR_OP_IC)
REG_HANDLES(RBC_LOAD_ATTR_BRANCH_IC)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_exec_load_attr(self, rc, R, here, op, A, REG_ATTR_OBJECT(inst, A),
                           REG_NAMES[REG_ATTR_NAME(inst)], REG_PROFILING))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_METHOD)
REG_HANDLES(RBC_LOAD_METHOD)
REG_HANDLES(RBC_LOAD_METHOD_IC)
REG_HANDLES(RBC_LOAD_METHOD_CALL_IC)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_exec_load_method(self, rc, R, here, op, A, REG_ATTR_OBJECT(inst, A),
                             REG_NAMES[REG_ATTR_NAME(inst)], REG_PROFILING))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_LOAD_SUBSCR_HANDLER(NAME)                                                       \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_LOAD_SUBSCR)                                                                \
REG_HANDLES(RBC_LOAD_SUBSCR_OP)                                                             \
REG_HANDLES(RBC_LOAD_SUBSCR_BRANCH)                                                         \
REG_HANDLER_BODY                                                                            \
    /* Container and key types: native regions index lists and tuples inline              \
     * (a list by its storage, which a code compiled without a frame in this             \
     * function has from here only). */                                                    \
    if(REG_PROFILING) {                                                                     \
        RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);                       \
        if(R[B].type == tp_list)                                                            \
            RegProfile__record_shape(rc, here, tp_list, reg_list_identity(&R[B]));          \
    }                                                                                       \
    if(R[B].type == tp_dict) REG_GOTO(subscr_dict);                                         \
    if(reg_fast_getitem(self, &R[B], &R[C], &R[A])) REG_DISPATCH_NEXT();                    \
    REG_GOTO(subscr_slow);                                                                  \
REG_HANDLER_END
REG_LOAD_SUBSCR_HANDLER(LOAD_SUBSCR)
/* dict[key]: the primitive-key probe is a call, kept out of the indexing handler. */
REG_COLD_BEGIN(subscr_dict)
REG_HANDLER_BODY
    if(reg_fast_getitem(self, &R[B], &R[C], &R[A])) REG_DISPATCH_NEXT();
    REG_GOTO(subscr_slow);
REG_HANDLER_END
REG_COLD_BEGIN(subscr_slow)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!py_getitem(&R[B], &R[C])) REG_FAIL();
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_GLOBAL)
REG_HANDLES(RBC_STORE_GLOBAL)
REG_HANDLER_BODY
    if(!reg_exec_store_global(self, frame, rc, R, here, A, REG_NAMES[RBC_BX(inst)]))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_ATTR)
REG_HANDLES(RBC_STORE_ATTR)
REG_HANDLES(RBC_STORE_ATTR_IC)
REG_HANDLER_BODY
    if(!reg_exec_store_attr(self, frame, rc, R, here, REG_SOURCE_IP(), op, A,
                            REG_ATTR_OBJECT(inst, A + 1u), REG_NAMES[REG_ATTR_NAME(inst)]))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_SUBSCR)
REG_HANDLES(RBC_STORE_SUBSCR)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_exec_store_subscr(self, &R[B], &R[C], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(DELETE_FAST)
REG_HANDLES(RBC_DELETE_FAST)
REG_HANDLER_BODY
    if(py_isnil(&R[A])) {
        py_Name name = REG_VARNAMES[A];
        UnboundLocalError(name);
        REG_FAIL();
    }
    py_newnil(&R[A]);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(DELETE_GLOBAL)
REG_HANDLES(RBC_DELETE_GLOBAL)
REG_HANDLER_BODY
    {
    py_Name name = REG_NAMES[RBC_BX(inst)];
    int res = Frame__delglobal(frame, name);
    if(res == 1) REG_DISPATCH_NEXT();
    if(res == -1) REG_FAIL();
    NameError(name);
    REG_FAIL();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(DELETE_ATTR)
REG_HANDLES(RBC_DELETE_ATTR)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    py_Name name = REG_NAMES[RBC_BX(inst)];
    if(!py_delattr(&R[A], name)) REG_FAIL();
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(DELETE_SUBSCR)
REG_HANDLES(RBC_DELETE_SUBSCR)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_exec_delete_subscr(self, &R[A], &R[B])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_IMAG)
REG_HANDLES(RBC_BUILD_IMAG)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!RegVM__slow_build_imag(self, &R[A], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_BYTES)
REG_HANDLES(RBC_BUILD_BYTES)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    py_Ref string = (py_Ref)&REG_CONSTS[RBC_BX(inst)];
    int size;
    const char* data = py_tostrn(string, &size);
    unsigned char* p = py_newbytes(&R[A], size);
    memcpy(p, data, (size_t)size);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_TUPLE)
REG_HANDLES(RBC_BUILD_TUPLE)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    uint8_t count = C;
    bool need_track = false;
    py_Ref p = py_newtuple(&R[A], count);
    for(uint8_t i = 0; i < count; i++) {
        p[i] = R[B + i];
        if(p[i].is_ptr) need_track = true;
    }
    if(!need_track) R[A]._obj->gc_marked |= TINYPY_GC_UNTRACKED;
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_LIST)
REG_HANDLES(RBC_BUILD_LIST)
REG_HANDLER_BODY
    REG_SYNC_IP();
    tinypy_list_from_values(&R[A], &R[B], C);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_DICT)
REG_HANDLES(RBC_BUILD_DICT)
REG_HANDLER_BODY
    REG_SYNC_IP();
    py_newdict(&R[A]);
    tinypy_dict_reserve(&R[A], C);
    for(uint8_t i = 0; i < C; i++) {
        if(!py_dict_setitem(&R[A], &R[B + i * 2], &R[B + i * 2 + 1]))
            REG_FAIL();
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_SLICE)
REG_HANDLES(RBC_BUILD_SLICE)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    py_Ref slots = py_newslice(py_retval());
    slots[0] = R[A];
    slots[1] = R[A + 1];
    slots[2] = R[A + 2];
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_STRING)
REG_HANDLES(RBC_BUILD_STRING)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!RegVM__slow_build_string(self, &R[A], &R[B], C)) REG_FAIL();
    REG_DISPATCH_NEXT();

/* Integer % and // are frequent in loops: skip the generic binary path. */
REG_HANDLER_END

REG_HANDLER_BEGIN(FLOORDIV)
REG_HANDLES(RBC_FLOORDIV)
REG_HANDLES(RBC_MOD)
REG_HANDLER_BODY
    if(R[B].type == tp_int && R[C].type == tp_int && R[C]._i64 != 0 &&
       !(R[C]._i64 == -1 && R[B]._i64 == INT64_MIN)) { /* INT64_MIN // -1 is a bigint: generic path */
        if(REG_PROFILING) RegProfile__record_type_pair(rc, here, tp_int, tp_int);
        const py_i64 lhs = R[B]._i64, rhs = R[C]._i64;
        py_newint(&R[A], op == RBC_MOD ? tinypy_int_mod(lhs, rhs) : tinypy_int_floordiv(lhs, rhs));
        REG_DISPATCH_NEXT();
    }
    {
        /* Read the types first: A may alias B or C. */
        const py_Type lhs_type = R[B].type, rhs_type = R[C].type;
        if(reg_float_divmod(self, &R[A], &R[B], &R[C], op == RBC_MOD)) {
            if(REG_PROFILING) RegProfile__record_type_pair(rc, here, lhs_type, rhs_type);
            REG_DISPATCH_NEXT();
        }
    }
    REG_GOTO(generic_binary);
/* Numeric true division (int/float mixes) by a non-zero divisor. */
REG_HANDLER_END

REG_HANDLER_BEGIN(TRUEDIV)
REG_HANDLES(RBC_TRUEDIV)
REG_HANDLER_BODY
    if(reg_isnum(&R[B]) && reg_isnum(&R[C])) {
        const py_f64 divisor = reg_tof64(&R[C]);
        if(divisor != 0.0) { /* zero keeps the ordinary ZeroDivisionError */
            if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);
            py_newfloat(&R[A], reg_tof64(&R[B]) / divisor);
            REG_DISPATCH_NEXT();
        }
    }
    REG_GOTO(generic_binary);
REG_HANDLER_END

REG_HANDLER_BEGIN(ADD)
REG_HANDLES(RBC_ADD)
REG_HANDLES(RBC_SUB)
REG_HANDLES(RBC_MUL)
REG_HANDLES(RBC_POW)
REG_HANDLES(RBC_LSHIFT)
REG_HANDLES(RBC_RSHIFT)
REG_HANDLES(RBC_BITAND)
REG_HANDLES(RBC_BITOR)
REG_HANDLES(RBC_BITXOR)
REG_HANDLES(RBC_MATMUL)
REG_HANDLES(RBC_CMP_LT)
REG_HANDLES(RBC_CMP_LE)
REG_HANDLES(RBC_CMP_EQ)
REG_HANDLES(RBC_CMP_NE)
REG_HANDLES(RBC_CMP_GT)
REG_HANDLES(RBC_CMP_GE)
REG_HANDLER_BODY
    REG_LABEL(generic_binary)
    {
    py_Type lhs_type = R[B].type;
    py_Type rhs_type = R[C].type;
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, lhs_type, rhs_type);
    if(!reg_binary(self, frame, REG_SOURCE_IP(), op, &R[A], &R[B], &R[C])) REG_FAIL();
    reg_maybe_quicken_binary(rc, here, op, lhs_type, rhs_type);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

/*
 * One handler per specialized arithmetic/compare opcode: OPC is a constant in
 * each expansion, so neither the kind of operation nor the int/num flavour
 * needs a runtime switch (the shared handler compiled that into a second
 * indirect branch). A type miss goes to binary_spec_slow.
 */
#define REG_BINARY_SPEC_HANDLER(NAME, OPC)                                                         \
REG_HANDLER_BEGIN(NAME)                                                                            \
REG_HANDLES(OPC)                                                                                   \
REG_HANDLER_BODY                                                                                   \
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);              \
    if(reg_is_int_specialization(OPC) && R[B].type == tp_int && R[C].type == tp_int) {           \
        const py_i64 lhs = R[B]._i64, rhs = R[C]._i64;                                            \
        if(reg_specialized_base(OPC) >= RBC_CMP_LT) {                                              \
            py_newbool(&R[A], reg_compare_i64(OPC, lhs, rhs));                                     \
            REG_DISPATCH_NEXT();                                                                   \
        }                                                                                          \
        py_i64 res;                                                                                \
        const bool fits = reg_specialized_base(OPC) == RBC_ADD ? tinypy_i64_add(lhs, rhs, &res)    \
                          : reg_specialized_base(OPC) == RBC_SUB ? tinypy_i64_sub(lhs, rhs, &res)  \
                                                                  : tinypy_i64_mul(lhs, rhs, &res); \
        if(TINYPY_REGVM_LIKELY(fits)) {                                                            \
            py_newint(&R[A], res);                                                                 \
            REG_DISPATCH_NEXT();                                                                   \
        }                                                                                          \
        REG_GOTO(binary_spec_overflow); /* the exact result is a bigint */                         \
    }                                                                                              \
    if(reg_is_num_specialization(OPC) && reg_isnum(&R[B]) && reg_isnum(&R[C]) &&                  \
       (R[B].type == tp_float || R[C].type == tp_float)) {                                        \
        const py_f64 lhs = reg_tof64(&R[B]), rhs = reg_tof64(&R[C]);                              \
        switch(reg_specialized_base(OPC)) {                                                        \
            case RBC_ADD: py_newfloat(&R[A], lhs + rhs); break;                                   \
            case RBC_SUB: py_newfloat(&R[A], lhs - rhs); break;                                   \
            case RBC_MUL: py_newfloat(&R[A], lhs * rhs); break;                                   \
            default: py_newbool(&R[A], reg_compare_f64(OPC, lhs, rhs)); break;                   \
        }                                                                                          \
        REG_DISPATCH_NEXT();                                                                       \
    }                                                                                              \
    REG_GOTO(binary_spec_slow);                                                                    \
REG_HANDLER_END
REG_BINARY_SPEC_HANDLER(ADD_INT, RBC_ADD_INT)
REG_BINARY_SPEC_HANDLER(SUB_INT, RBC_SUB_INT)
REG_BINARY_SPEC_HANDLER(MUL_INT, RBC_MUL_INT)
REG_BINARY_SPEC_HANDLER(ADD_NUM, RBC_ADD_NUM)
REG_BINARY_SPEC_HANDLER(SUB_NUM, RBC_SUB_NUM)
REG_BINARY_SPEC_HANDLER(MUL_NUM, RBC_MUL_NUM)
REG_BINARY_SPEC_HANDLER(CMP_LT_INT, RBC_CMP_LT_INT)
REG_BINARY_SPEC_HANDLER(CMP_LE_INT, RBC_CMP_LE_INT)
REG_BINARY_SPEC_HANDLER(CMP_EQ_INT, RBC_CMP_EQ_INT)
REG_BINARY_SPEC_HANDLER(CMP_NE_INT, RBC_CMP_NE_INT)
REG_BINARY_SPEC_HANDLER(CMP_GT_INT, RBC_CMP_GT_INT)
REG_BINARY_SPEC_HANDLER(CMP_GE_INT, RBC_CMP_GE_INT)
REG_BINARY_SPEC_HANDLER(CMP_LT_NUM, RBC_CMP_LT_NUM)
REG_BINARY_SPEC_HANDLER(CMP_LE_NUM, RBC_CMP_LE_NUM)
REG_BINARY_SPEC_HANDLER(CMP_EQ_NUM, RBC_CMP_EQ_NUM)
REG_BINARY_SPEC_HANDLER(CMP_NE_NUM, RBC_CMP_NE_NUM)
REG_BINARY_SPEC_HANDLER(CMP_GT_NUM, RBC_CMP_GT_NUM)
REG_BINARY_SPEC_HANDLER(CMP_GE_NUM, RBC_CMP_GE_NUM)
REG_COLD_BEGIN(binary_spec_slow)
REG_HANDLER_BODY
    const RegOpcode base = reg_specialized_base(op);
    (void)reg_specialization_miss(rc, here, base);
    if(!reg_binary(self, frame, REG_SOURCE_IP(), base, &R[A], &R[B], &R[C])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END
/* int64 overflow: the site keeps its specialization; reg_binary promotes. */
REG_COLD_BEGIN(binary_spec_overflow)
REG_HANDLER_BODY
    if(!reg_binary(self, frame, REG_SOURCE_IP(), reg_specialized_base(op), &R[A], &R[B], &R[C])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

/* Likewise for the immediate forms: OPC constant, int and float operands inline. */
#define REG_I8_HANDLER(NAME, OPC)                                                                  \
REG_HANDLER_BEGIN(NAME)                                                                            \
REG_HANDLES(OPC)                                                                                   \
REG_HANDLER_BODY                                                                                   \
    const py_i64 imm = (py_i64)RBC_I8(inst);                                                       \
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, tp_int);                 \
    if(R[B].type == tp_int) {                                                                      \
        const py_i64 lhs = R[B]._i64;                                                              \
        if(OPC != RBC_ADD_I8 && OPC != RBC_SUB_I8 && OPC != RBC_MUL_I8) {                          \
            py_newbool(&R[A], reg_compare_i64(OPC, lhs, imm));                                     \
            REG_DISPATCH_NEXT();                                                                   \
        }                                                                                          \
        py_i64 res;                                                                                \
        const bool fits = OPC == RBC_ADD_I8 ? tinypy_i64_add(lhs, imm, &res)                       \
                          : OPC == RBC_SUB_I8 ? tinypy_i64_sub(lhs, imm, &res)                     \
                                               : tinypy_i64_mul(lhs, imm, &res);                   \
        if(TINYPY_REGVM_LIKELY(fits)) {                                                            \
            py_newint(&R[A], res);                                                                 \
            REG_DISPATCH_NEXT();                                                                   \
        }                                                                                          \
        REG_GOTO(i8_slow); /* int64 overflow: reg_binary promotes */                               \
    }                                                                                              \
    if(R[B].type == tp_float) {                                                                    \
        const py_f64 lhs = R[B]._f64, rhs = (py_f64)imm;                                           \
        switch(OPC) {                                                                              \
            case RBC_ADD_I8: py_newfloat(&R[A], lhs + rhs); break;                                \
            case RBC_SUB_I8: py_newfloat(&R[A], lhs - rhs); break;                                \
            case RBC_MUL_I8: py_newfloat(&R[A], lhs * rhs); break;                                \
            default: py_newbool(&R[A], reg_compare_f64(OPC, lhs, rhs)); break;                   \
        }                                                                                          \
        REG_DISPATCH_NEXT();                                                                       \
    }                                                                                              \
    REG_GOTO(i8_slow);                                                                             \
REG_HANDLER_END
REG_I8_HANDLER(ADD_I8, RBC_ADD_I8)
REG_I8_HANDLER(SUB_I8, RBC_SUB_I8)
REG_I8_HANDLER(MUL_I8, RBC_MUL_I8)
REG_I8_HANDLER(CMP_LT_I8, RBC_CMP_LT_I8)
REG_I8_HANDLER(CMP_LE_I8, RBC_CMP_LE_I8)
REG_I8_HANDLER(CMP_EQ_I8, RBC_CMP_EQ_I8)
REG_I8_HANDLER(CMP_NE_I8, RBC_CMP_NE_I8)
REG_I8_HANDLER(CMP_GT_I8, RBC_CMP_GT_I8)
REG_I8_HANDLER(CMP_GE_I8, RBC_CMP_GE_I8)
REG_COLD_BEGIN(i8_slow)
REG_HANDLER_BODY
    py_TValue rhs;
    py_newint(&rhs, (py_i64)RBC_I8(inst));
    RegOpcode base;
    switch(op) {
        case RBC_ADD_I8: base = RBC_ADD; break;
        case RBC_SUB_I8: base = RBC_SUB; break;
        case RBC_MUL_I8: base = RBC_MUL; break;
        case RBC_CMP_LT_I8: base = RBC_CMP_LT; break;
        case RBC_CMP_LE_I8: base = RBC_CMP_LE; break;
        case RBC_CMP_EQ_I8: base = RBC_CMP_EQ; break;
        case RBC_CMP_NE_I8: base = RBC_CMP_NE; break;
        case RBC_CMP_GT_I8: base = RBC_CMP_GT; break;
        case RBC_CMP_GE_I8: base = RBC_CMP_GE; break;
        default: c11__unreachable();
    }
    if(!reg_binary(self, frame, REG_SOURCE_IP(), base, &R[A], &R[B], &rhs)) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

/* The _COMMIT forms run as their base instruction (see LOAD_GLOBAL). */
REG_HANDLER_BEGIN(ADD_I8_COMMIT)
REG_HANDLES(RBC_ADD_I8_COMMIT)
REG_HANDLES(RBC_SUB_I8_COMMIT)
REG_HANDLES(RBC_MUL_I8_COMMIT)
REG_HANDLER_BODY
    switch(op) {
        case RBC_ADD_I8_COMMIT: REG_REDISPATCH_AS(RBC_ADD_I8);
        case RBC_SUB_I8_COMMIT: REG_REDISPATCH_AS(RBC_SUB_I8);
        default: REG_REDISPATCH_AS(RBC_MUL_I8);
    }
REG_HANDLER_END

#define REG_CMP_BRANCH_HANDLER(NAME)                                                        \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_CMP_BRANCH)                                                                 \
REG_HANDLER_BODY                                                                            \
    {                                                                                       \
    RegBytecode ext = REG_FETCH_WORD();                                                     \
    c11__rtassert(RBC_OP(ext) == RBC_SUPER_DATA);                                           \
    RegOpcode cmp = reg_compare_code_opcode(C);                                             \
    int truth;                                                                              \
    /* Operand types let the JIT keep compare-branches inside numeric regions. */           \
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[A].type, R[B].type);         \
    if(R[A].type == tp_int && R[B].type == tp_int) {                                        \
        truth = reg_compare_i64(cmp, R[A]._i64, R[B]._i64);                                 \
    } else if(reg_isnum(&R[A]) && reg_isnum(&R[B])) {                                       \
        truth = reg_compare_f64(cmp, reg_tof64(&R[A]), reg_tof64(&R[B]));                   \
    } else {                                                                                \
        REG_SET_NEXT_FROM_HERE(1); /* the slow handler re-reads the payload word */         \
        REG_GOTO(cmp_branch_slow);                                                          \
    }                                                                                       \
    REG_CMP_BRANCH_TAKE(truth, ext);                                                        \
}                                                                                           \
REG_HANDLER_END
REG_CMP_BRANCH_HANDLER(CMP_BRANCH)
REG_COLD_BEGIN(cmp_branch_slow)
REG_HANDLER_BODY
    RegBytecode ext = REG_FETCH_WORD();
    RegOpcode cmp = reg_compare_code_opcode(C);
    py_TValue result;
    REG_SYNC_IP();
    if(!RegVM__slow_binary(cmp, &result, &R[A], &R[B])) REG_FAIL();
    int truth = tinypy_ceval_bool(&result);
    if(truth < 0) REG_FAIL();
    REG_CMP_BRANCH_TAKE(truth, ext);
REG_HANDLER_END

#define REG_CMP_I8_BRANCH_HANDLER(NAME)                                                     \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_CMP_I8_BRANCH)                                                              \
REG_HANDLER_BODY                                                                            \
    {                                                                                       \
    RegBytecode ext = REG_FETCH_WORD();                                                     \
    c11__rtassert(RBC_OP(ext) == RBC_SUPER_DATA);                                           \
    RegOpcode cmp = reg_compare_code_opcode(C);                                             \
    py_i64 imm = (py_i64)(int8_t)B;                                                         \
    int truth;                                                                              \
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[A].type, tp_int);            \
    if(R[A].type == tp_int) {                                                               \
        truth = reg_compare_i64(cmp, R[A]._i64, imm);                                       \
    } else if(R[A].type == tp_float) {                                                      \
        truth = reg_compare_f64(cmp, R[A]._f64, (py_f64)imm);                               \
    } else {                                                                                \
        REG_SET_NEXT_FROM_HERE(1); /* the slow handler re-reads the payload word */         \
        REG_GOTO(cmp_i8_branch_slow);                                                       \
    }                                                                                       \
    REG_CMP_BRANCH_TAKE(truth, ext);                                                        \
}                                                                                           \
REG_HANDLER_END
REG_CMP_I8_BRANCH_HANDLER(CMP_I8_BRANCH)
REG_COLD_BEGIN(cmp_i8_branch_slow)
REG_HANDLER_BODY
    RegBytecode ext = REG_FETCH_WORD();
    RegOpcode cmp = reg_compare_code_opcode(C);
    py_TValue rhs;
    py_newint(&rhs, (py_i64)(int8_t)B);
    py_TValue result;
    REG_SYNC_IP();
    if(!RegVM__slow_binary(cmp, &result, &R[A], &rhs)) REG_FAIL();
    int truth = tinypy_ceval_bool(&result);
    if(truth < 0) REG_FAIL();
    REG_CMP_BRANCH_TAKE(truth, ext);
REG_HANDLER_END

REG_HANDLER_BEGIN(SUPER_DATA)
REG_HANDLES(RBC_SUPER_DATA)
REG_HANDLER_BODY
    c11__abort("entered register superinstruction payload");
REG_HANDLER_END

/* `is` / `is not`: py_isidentical() inline for the common cases; the rest (str, nativefunc, ...) out of line. */
#define REG_IS_HANDLER(NAME, OPC)                                                                  \
REG_HANDLER_BEGIN(NAME)                                                                            \
REG_HANDLES(OPC)                                                                                   \
REG_HANDLER_BODY                                                                                   \
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);              \
    const py_Type _t = R[B].type;                                                                  \
    bool value;                                                                                    \
    if(_t != R[C].type) value = false;                                                             \
    else if(_t == tp_int) value = R[B]._i64 == R[C]._i64;                                          \
    else if(_t == tp_NoneType) value = true;                                                       \
    else if(_t == tp_bool) value = R[B]._bool == R[C]._bool;                                       \
    else if(_t != tp_str && _t != tp_nativefunc && R[B].is_ptr && R[C].is_ptr)                     \
        value = R[B]._obj == R[C]._obj;                                                            \
    else REG_GOTO(is_slow);                                                                        \
    py_newbool(&R[A], OPC == RBC_IS_NOT ? !value : value);                                         \
    REG_DISPATCH_NEXT();                                                                           \
REG_HANDLER_END
REG_IS_HANDLER(IS, RBC_IS)
REG_IS_HANDLER(IS_NOT, RBC_IS_NOT)
REG_COLD_BEGIN(is_slow)
REG_HANDLER_BODY
    bool value = py_isidentical(&R[B], &R[C]);
    if(op == RBC_IS_NOT) value = !value;
    py_newbool(&R[A], value);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(CONTAINS)
REG_HANDLES(RBC_CONTAINS)
REG_HANDLES(RBC_NOT_CONTAINS)
REG_HANDLER_BODY
    REG_SYNC_IP();
    /* Container and needle types: native regions probe dicts inline. */
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[C].type);
    if(!reg_exec_contains(self, &R[A], &R[B], &R[C], op == RBC_NOT_CONTAINS))
        REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

/*
 * -x, and +x: one handler (a handler of its own for POS, a rare opcode,
 * would move the cold handlers and the replicas, which follow the handlers
 * in opcode order, and that made an untouched benchmark 7 % slower with the
 * same instructions).
 */
REG_HANDLER_BEGIN(NEG)
REG_HANDLES(RBC_NEG)
REG_HANDLES(RBC_POS)
REG_HANDLER_BODY
    /* The operand type lets the JIT keep negations inside numeric regions. */
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[B].type);
    /* An exact int or float in line, while int's and float's __neg__ and
     * __pos__ are the C ones (VM::reg_numeric_unary). INT64_MIN has no
     * negation in 64 bits: int.__neg__ makes it. -x, not 0.0 - x, which is
     * 0.0 for 0.0; +x is x. Anything else (bool, which is no int here,
     * instances, a replaced method) calls its type's method. */
    if(R[B].type == tp_int && R[B]._i64 != INT64_MIN && self->reg_numeric_unary) {
        py_newint(&R[A], op == RBC_NEG ? -R[B]._i64 : R[B]._i64);
    } else if(R[B].type == tp_float && self->reg_numeric_unary) {
        py_newfloat(&R[A], op == RBC_NEG ? -R[B]._f64 : R[B]._f64);
    } else {
        REG_GOTO(neg_slow);
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END
REG_COLD_BEGIN(neg_slow)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!tinypy_unary_op(op == RBC_NEG ? __neg__ : __pos__, &R[B])) REG_FAIL();
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_NOT_HANDLER(NAME)                                                               \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_NOT)                                                                        \
REG_HANDLER_BODY                                                                            \
    {                                                                                       \
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[B].type);         \
    int value;                                                                              \
    REG_FAST_TRUTH(value, &R[B], not_slow);                                                 \
    py_newbool(&R[A], !value);                                                              \
    REG_DISPATCH_NEXT();                                                                    \
}                                                                                           \
REG_HANDLER_END
REG_NOT_HANDLER(NOT)
REG_COLD_BEGIN(not_slow)
REG_HANDLER_BODY
    REG_SYNC_IP();
    int value = py_bool(&R[B]);
    if(value < 0) REG_FAIL();
    py_newbool(&R[A], !value);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(INVERT)
REG_HANDLES(RBC_INVERT)
REG_HANDLER_BODY
    if(REG_PROFILING) RegProfile__record_type_pair(rc, here, R[B].type, R[B].type);
    if(R[B].type == tp_int) {
        py_newint(&R[A], ~R[B]._i64);
    } else {
        REG_SYNC_IP();
        if(!tinypy_unary_op(__invert__, &R[B])) REG_FAIL();
        R[A] = self->last_retval;
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_GET_ITER_HANDLER(NAME)                                                          \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_GET_ITER)                                                                   \
REG_HANDLER_BODY                                                                            \
    REG_SYNC_IP();                                                                          \
    if(!py_iter(&R[B])) REG_FAIL();                                                         \
    R[A] = self->last_retval;                                                               \
    REG_DISPATCH_NEXT();                                                                    \
REG_HANDLER_END
REG_GET_ITER_HANDLER(GET_ITER)

REG_HANDLER_BEGIN(FOR_ITER)
REG_HANDLES(RBC_FOR_ITER)
REG_HANDLER_BODY
    {
    py_Type iterator_type = R[A].type;
    if(iterator_type == tp_generator ||
       (iterator_type != tp_array2d_like_iterator && iterator_type != tp_list_iterator &&
        iterator_type != tp_tuple_iterator && iterator_type != tp_dict_iterator &&
        iterator_type != tp_range_iterator && iterator_type != tp_str_iterator)) {
        REG_SYNC_IP();
    }
    int res = tinypy_ceval_next(&R[A]);
    if(res < 0) REG_FAIL();
    if(REG_PROFILING) RegProfile__record_branch(rc, here, res == 0);
    if(res) {
        R[A + 1] = self->last_retval;
        REG_FOR_STORE_ITEM();
    } else {
        REG_BRANCH_REL(RBC_SBX(inst));
    }

    RegOpcode specialized = reg_iterator_specialization(iterator_type);
    if(specialized != RBC_NOP && RBC_OP(REG_WORD_HERE()) == RBC_FOR_ITER) {
        RegRuntimeSite* site = &runtime_sites[here];
        if(reg_observe(site, (uint32_t)(uint16_t)iterator_type)) {
            reg_mark_quickened(rc, here, specialized);
        }
    }
    REG_DISPATCH_NEXT();
}

/*
 * The common iterators step in place: the item goes straight into
 * R[A + 1], with no call and no round trip through py_retval().
 * Any other iterator type takes the shared path below, which also
 * counts the specialization miss.
 */
REG_HANDLER_END

#define REG_FOR_RANGE_HANDLER(NAME)                                                           \
REG_HANDLER_BEGIN(NAME)                                                                       \
REG_HANDLES(RBC_FOR_RANGE)                                                                    \
REG_HANDLER_BODY                                                                              \
    if(TINYPY_REGVM_LIKELY(R[A].type == tp_range_iterator)) {                                 \
        RangeIterator* it = reg_fixed_userdata(&R[A], 0);                                      \
        const py_i64 current = it->current;                                                   \
        const bool more = it->range.step > 0 ? current < it->range.stop                       \
                                             : current > it->range.stop;                      \
        if(REG_PROFILING) RegProfile__record_branch(rc, here, !more);                         \
        if(more) {                                                                            \
            it->current = RangeIterator__advance(it, current);                                \
            py_newint(&R[A + 1], current);                                                    \
            REG_FOR_STORE_ITEM();                                                             \
        } else {                                                                              \
            REG_BRANCH_REL(RBC_SBX(inst));                                                    \
        }                                                                                     \
        REG_DISPATCH_NEXT();                                                                  \
    }                                                                                         \
    REG_GOTO(for_specialized);                                                                \
REG_HANDLER_END
REG_FOR_RANGE_HANDLER(FOR_RANGE)

#define REG_FOR_LIST_HANDLER(NAME)                                                            \
REG_HANDLER_BEGIN(NAME)                                                                       \
REG_HANDLES(RBC_FOR_LIST)                                                                     \
REG_HANDLER_BODY                                                                              \
    if(TINYPY_REGVM_LIKELY(R[A].type == tp_list_iterator)) {                                  \
        list_iterator* it = reg_fixed_userdata(&R[A], 1);                                      \
        const bool more = it->index < it->vec->length;                                        \
        if(REG_PROFILING) {                                                                   \
            RegProfile__record_branch(rc, here, !more);                                       \
            /* the list's storage: a region steps it in registers by that */                  \
            RegProfile__record_shape(rc, here, tp_list_iterator, reg_iter_identity(&R[A]));   \
        }                                                                                     \
        if(more) {                                                                            \
            List__load((List*)it->vec, it->index++, &R[A + 1]);                               \
            REG_FOR_STORE_ITEM();                                                             \
        } else {                                                                              \
            REG_BRANCH_REL(RBC_SBX(inst));                                                    \
        }                                                                                     \
        REG_DISPATCH_NEXT();                                                                  \
    }                                                                                         \
    REG_GOTO(for_specialized);                                                                \
REG_HANDLER_END
REG_FOR_LIST_HANDLER(FOR_LIST)

#define REG_FOR_TUPLE_HANDLER(NAME)                                                           \
REG_HANDLER_BEGIN(NAME)                                                                       \
REG_HANDLES(RBC_FOR_TUPLE)                                                                    \
REG_HANDLER_BODY                                                                              \
    if(TINYPY_REGVM_LIKELY(R[A].type == tp_tuple_iterator)) {                                 \
        tuple_iterator* it = reg_fixed_userdata(&R[A], 1);                                     \
        const bool more = it->index < it->length;                                             \
        if(REG_PROFILING) RegProfile__record_branch(rc, here, !more);                         \
        if(more) {                                                                            \
            R[A + 1] = it->p[it->index++];                                                    \
            REG_FOR_STORE_ITEM();                                                             \
        } else {                                                                              \
            REG_BRANCH_REL(RBC_SBX(inst));                                                    \
        }                                                                                     \
        REG_DISPATCH_NEXT();                                                                  \
    }                                                                                         \
    REG_GOTO(for_specialized);                                                                \
REG_HANDLER_END
REG_FOR_TUPLE_HANDLER(FOR_TUPLE)

REG_HANDLER_BEGIN(FOR_GENERATOR)
REG_HANDLES(RBC_FOR_GENERATOR)
REG_HANDLES(RBC_FOR_ARRAY2D)
REG_HANDLES(RBC_FOR_DICT)
REG_HANDLES(RBC_FOR_DICT_UNPACK)
REG_HANDLES(RBC_FOR_UNPACK)
REG_HANDLES(RBC_FOR_STR)
REG_HANDLER_BODY
    REG_LABEL(for_specialized)
    {
    /* A generator runs inside this activation (REG_GEN_ENTER). */
    if(op == RBC_FOR_GENERATOR && R[A].type == tp_generator) REG_GOTO(gen_for);
    /* FOR_UNPACK steps any iterator here (reg_specialized_next), then
     * unpacks out of line: the in-place handlers above stay small. */
    if(op == RBC_FOR_GENERATOR || op == RBC_FOR_UNPACK) REG_SYNC_IP();
    if((op == RBC_FOR_DICT || op == RBC_FOR_DICT_UNPACK || op == RBC_FOR_UNPACK) &&
       R[A].type == tp_dict_iterator && !slow_checks && !reg_slow_checks(self)) {
        /* `for k, v in d.items()`: the unpack that consumes the item
         * temporary receives key and value directly, no pair tuple. */
        const RegBytecode next = REG_PEEK_WORD();
        if(RBC_OP(next) == RBC_UNPACK_SEQUENCE && RBC_B(next) == A + 1u && RBC_C(next) == 2) {
            const int res = dict_items__iternext2(&R[A], &R[RBC_A(next)]);
            if(res != -2) {
                if(res < 0) REG_FAIL();
                if(op == RBC_FOR_DICT || op == RBC_FOR_UNPACK)
                    reg_rewrite_opcode(rc, here, RBC_FOR_DICT_UNPACK);
                runtime_sites[here].misses = 0;
                if(REG_PROFILING) RegProfile__record_branch(rc, here, res == 0);
                if(res) REG_SKIP(1); /* the unpack is done */
                else REG_BRANCH_REL(RBC_SBX(inst));
                REG_DISPATCH_NEXT();
            }
        }
    }
    if(op == RBC_FOR_UNPACK && (R[A].type == tp_enumerate || R[A].type == tp_zip) && !slow_checks &&
       !reg_slow_checks(self)) {
        /* `for i, x in enumerate(...)`, `for a, b in zip(...)`: likewise. */
        const RegBytecode next = REG_PEEK_WORD();
        if(RBC_OP(next) == RBC_UNPACK_SEQUENCE && RBC_B(next) == A + 1u && RBC_C(next) == 2) {
            const int res = tinypy_pair_iternext2(&R[A], &R[RBC_A(next)]);
            if(res != -2) {
                if(res < 0) REG_FAIL();
                if(REG_PROFILING) RegProfile__record_branch(rc, here, res == 0);
                if(res) REG_SKIP(1); /* the unpack is done */
                else REG_BRANCH_REL(RBC_SBX(inst));
                REG_DISPATCH_NEXT();
            }
        }
    }
    int res = reg_specialized_next(op, &R[A]);
    if(res == -2) {
        if(op != RBC_FOR_UNPACK) (void)reg_specialization_miss(rc, here, RBC_FOR_ITER);
        REG_SYNC_IP();
        res = tinypy_ceval_next(&R[A]);
    } else {
        runtime_sites[here].misses = 0;
    }
    if(res < 0) REG_FAIL();
    if(REG_PROFILING) RegProfile__record_branch(rc, here, res == 0);
    if(res) {
        R[A + 1] = self->last_retval;
        REG_FOR_UNPACK_ITEM();
    } else {
        REG_BRANCH_REL(RBC_SBX(inst));
    }
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

#define REG_JUMP_HANDLER(NAME)                                                              \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_JUMP)                                                                       \
REG_HANDLER_BODY                                                                            \
    REG_BRANCH_REL(RBC_SBX(inst)); REG_DISPATCH_NEXT();                                     \
REG_HANDLER_END
REG_JUMP_HANDLER(JUMP)

/* Conditional jumps: the polarity is a constant per opcode. */
#define REG_JUMP_IF_HANDLER(NAME, OPC)                                                             \
REG_HANDLER_BEGIN(NAME)                                                                            \
REG_HANDLES(OPC)                                                                                   \
REG_HANDLER_BODY                                                                                   \
    int value;                                                                                     \
    REG_FAST_TRUTH(value, &R[A], jump_if_slow);                                                    \
    const bool take = (OPC == RBC_JUMP_IF_FALSE || OPC == RBC_JUMP_IF_FALSE_OR_POP) ? !value : value; \
    if(REG_PROFILING) RegProfile__record_branch(rc, here, take);                                  \
    if(take) REG_BRANCH_REL(RBC_SBX(inst));                                                        \
    REG_DISPATCH_NEXT();                                                                           \
REG_HANDLER_END
REG_JUMP_IF_HANDLER(JUMP_IF_FALSE, RBC_JUMP_IF_FALSE)
REG_JUMP_IF_HANDLER(JUMP_IF_TRUE, RBC_JUMP_IF_TRUE)
REG_JUMP_IF_HANDLER(JUMP_IF_TRUE_OR_POP, RBC_JUMP_IF_TRUE_OR_POP)
REG_JUMP_IF_HANDLER(JUMP_IF_FALSE_OR_POP, RBC_JUMP_IF_FALSE_OR_POP)
REG_COLD_BEGIN(jump_if_slow)
REG_HANDLER_BODY
    REG_SYNC_IP();
    int value = py_bool(&R[A]);
    if(value < 0) REG_FAIL();
    bool take = op == RBC_JUMP_IF_FALSE || op == RBC_JUMP_IF_FALSE_OR_POP ? !value : value;
    if(REG_PROFILING) RegProfile__record_branch(rc, here, take);
    if(take) REG_BRANCH_REL(RBC_SBX(inst));
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(SHORTCUT_IF_FALSE_OR_POP)
REG_HANDLES(RBC_SHORTCUT_IF_FALSE_OR_POP)
REG_HANDLER_BODY
    {
    int value;
    REG_FAST_TRUTH(value, &R[A + 1], shortcut_slow);
    bool take = !value;
    if(REG_PROFILING) RegProfile__record_branch(rc, here, take);
    if(take) {
        py_newbool(&R[A], false);
        REG_BRANCH_REL(RBC_SBX(inst));
    }
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END
REG_COLD_BEGIN(shortcut_slow)
REG_HANDLER_BODY
    REG_SYNC_IP();
    int value = py_bool(&R[A + 1]);
    if(value < 0) REG_FAIL();
    bool take = !value;
    if(REG_PROFILING) RegProfile__record_branch(rc, here, take);
    if(take) {
        py_newbool(&R[A], false);
        REG_BRANCH_REL(RBC_SBX(inst));
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(JUMP_IF_NOT_MATCH)
REG_HANDLES(RBC_JUMP_IF_NOT_MATCH)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    /* A case is a value comparison, like `if subject == candidate`.
     * py_equal's identity shortcut is for container membership;
     * here even identical objects must get to run __eq__. */
    if(!py_eq(&R[A], &R[A + 1])) REG_FAIL();
    int equal = py_bool(py_retval());
    if(equal < 0) REG_FAIL();
    bool take = !equal;
    if(REG_PROFILING) RegProfile__record_branch(rc, here, take);
    if(take) REG_BRANCH_REL(RBC_SBX(inst));
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(CALL)
REG_HANDLES(RBC_CALL)
REG_HANDLES(RBC_CALL_IC)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_exec_call(self, rc, R, frame_limit, here, op, A, B, C, REG_PROFILING, true))
        REG_FAIL();
    /* The callee may have started tracing or armed a watchdog. */
    if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self) && !slow_checks)) REG_ENTER_SLOW_MODE();
    /* `x = f(...)`: the MOVE that stores the result usually comes
     * next. Run it here and save its dispatch, like the FOR_*
     * item stores (traced execution still steps it). */
    if(TINYPY_REGVM_LIKELY(!slow_checks)) {
        const RegBytecode _next = REG_PEEK_WORD();
        if(RBC_OP(_next) == RBC_MOVE && RBC_B(_next) == A) {
            R[RBC_A(_next)] = R[A];
            REG_SKIP(1);
        }
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#define REG_LIST_APPEND_HANDLER(NAME)                                                       \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_LIST_APPEND)                                                                \
REG_HANDLER_BODY                                                                            \
    /* Room left and a value the list's storage accepts: store in place. The first    \
     * append (empty vector), a full vector or a storage change take py_list_append(). */ \
    List* _list = reg_fixed_userdata(&R[A], 0);                                             \
    if(TINYPY_REGVM_LIKELY(_list->length < _list->capacity)) {                                 \
        PyObject__write_barrier_value(R[A]._obj, &R[B]);                                    \
        if(TINYPY_REGVM_LIKELY(List__store(_list, _list->length, &R[B]))) {                    \
            _list->length++;                                                                \
            REG_DISPATCH_NEXT();                                                            \
        }                                                                                   \
    }                                                                                       \
    py_list_append(&R[A], &R[B]);                                                           \
    REG_DISPATCH_NEXT();                                                                    \
REG_HANDLER_END
REG_LIST_APPEND_HANDLER(LIST_APPEND)

REG_HANDLER_BEGIN(DICT_ADD)
REG_HANDLES(RBC_DICT_ADD)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!py_dict_setitem(&R[A], &R[B], &R[C])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(UNPACK_SEQUENCE)
REG_HANDLES(RBC_UNPACK_SEQUENCE)
REG_HANDLER_BODY
    REG_SYNC_IP();
    /* Sequence type, length and list storage: native regions unpack in place. */
    if(REG_PROFILING) RegProfile__record_shape(rc, here, R[B].type, reg_unpack_identity(&R[B]));
    if(!RegVM__slow_unpack_sequence(&R[B], &R[A], C)) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(MATCH_PATTERN)
REG_HANDLES(RBC_MATCH_PATTERN)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!RegVM__slow_match_pattern(&R[B], &R[C], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(UNPACK_EX)
REG_HANDLES(RBC_UNPACK_EX)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!RegVM__slow_unpack_ex(&R[A], &R[A], C, B)) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(FORMAT_STRING)
REG_HANDLES(RBC_FORMAT_STRING)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    py_Ref spec = (py_Ref)&REG_CONSTS[RBC_BX(inst)];
    if(!tinypy_format_object(self, &R[A], py_tosv(spec))) REG_FAIL();
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

#define REG_RETURN_HANDLER(NAME)                                                            \
REG_HANDLER_BEGIN(NAME)                                                                     \
REG_HANDLES(RBC_RETURN)                                                                     \
REG_HANDLER_BODY                                                                            \
    self->last_retval = R[A];                                                               \
    VM__pop_frame(self);                                                                    \
    REG_LEAVE(RES_RETURN);                                                                  \
REG_HANDLER_END
REG_RETURN_HANDLER(RETURN)

REG_HANDLER_BEGIN(RETURN_NONE)
REG_HANDLES(RBC_RETURN_NONE)
REG_HANDLER_BODY
    py_newnone(&self->last_retval);
    VM__pop_frame(self);
    REG_LEAVE(RES_RETURN);
REG_HANDLER_END

REG_HANDLER_BEGIN(RAISE)
REG_HANDLES(RBC_RAISE)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(B == 3) {
        py_Ref handled = Frame__handled_exception(frame);
        if(!handled) {
            RuntimeError("No active exception to reraise");
            REG_FAIL();
        }
        self->unhandled_exc = *handled;
        REG_UNWIND();
    } else if(B == 0) {
        /* raise X: instantiate a class, then require a BaseException. */
        if(py_istype(&R[A], tp_type)) {
            if(!py_tpcall(py_totype(&R[A]), 0, NULL)) REG_FAIL();
            R[A] = self->last_retval;
        }
        if(!py_isinstance(&R[A], tp_BaseException)) {
            TypeError("exceptions must derive from BaseException");
            REG_FAIL();
        }
        py_raise(&R[A]);
    } else if(B == 1) {
        if(!py_str(&R[A])) REG_FAIL();
        py_exception(tp_AssertionError, "%s", py_tostr(py_retval()));
    } else {
        py_exception(tp_AssertionError, "");
    }
    REG_FAIL();

/*************** exception handling ***************/
REG_HANDLER_END

REG_HANDLER_BEGIN(BEGIN_TRY)
REG_HANDLES(RBC_BEGIN_TRY)
REG_HANDLER_BODY
    Frame__begin_try(frame, here + RBC_SBX(inst));
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(END_TRY)
REG_HANDLES(RBC_END_TRY)
REG_HANDLER_BODY
    VM__pop_exc_info(self, frame);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(HANDLE_EXCEPTION)
REG_HANDLES(RBC_HANDLE_EXCEPTION)
REG_HANDLER_BODY
    {
    FrameExcInfo* info = Frame__top_exc_info(frame);
    assert(info != NULL && py_isnil(&info->exc));
    info->exc = self->unhandled_exc;
    self->handled_exceptions += !py_isnil(&info->exc);
    py_newnil(&self->unhandled_exc);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(EXCEPTION_MATCH)
REG_HANDLES(RBC_EXCEPTION_MATCH)
REG_HANDLER_BODY
    {
    REG_SYNC_IP();
    int matched = reg_exception_match(frame, &R[B]);
    if(matched < 0) REG_FAIL();
    py_newbool(&R[A], matched);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(PUSH_EXCEPTION)
REG_HANDLES(RBC_PUSH_EXCEPTION)
REG_HANDLER_BODY
    {
    FrameExcInfo* info = Frame__top_exc_info(frame);
    assert(info != NULL && !py_isnil(&info->exc));
    R[A] = info->exc;
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(RE_RAISE)
REG_HANDLES(RBC_RE_RAISE)
REG_HANDLER_BODY
    {
    /* HANDLE_EXCEPTION took the exception out of flight; put it back. */
    assert(py_isnil(&self->unhandled_exc));
    FrameExcInfo* info = Frame__top_exc_info(frame);
    assert(info != NULL && !py_isnil(&info->exc));
    self->unhandled_exc = info->exc;
    VM__pop_exc_info(self, frame);
    REG_UNWIND();
}

/*************** suspension ***************/
REG_HANDLER_END

REG_HANDLER_BEGIN(YIELD)
REG_HANDLES(RBC_YIELD)
REG_HANDLER_BODY
    if(B) {
        py_newnone(&self->last_retval);
    } else {
        self->last_retval = R[A];
    }
    REG_SYNC_IP();
    resume->pc = REG_NEXT_INDEX();
    resume->yielded = true;
#if TINYPY_REGVM_DISPATCH_TAILCALL
    /* Inside its resumer's activation: straight back to the instruction
     * that entered it (what reg_gen_leave() does for a suspension, without
     * the way through reg_run()). */
    if(ex->gen != NULL) REG_GOTO(gen_yield);
#endif
    REG_LEAVE(RES_YIELD);
REG_HANDLER_END

#define REG_GEN_YIELD_BACK(gx, suspended)                                                          \
    do {                                                                                           \
        RegExec* const pex = (gx)->parent_ex;                                                      \
        (gx)->ex.root->inner = pex->gen;                                                           \
        self->generator_depth--;                                                                   \
        (suspended)->resume_pc = (gx)->rs.pc;                                                      \
        (suspended)->yielded = true;                                                               \
        (suspended)->state = 1;                                                                    \
        self->top_frame = (gx)->parent_frame;                                                      \
        self->stack.sp = pex->limit;                                                               \
        const RegEntry* const pip = (gx)->parent_ip;                                               \
        if((gx)->value != NULL)                                                                    \
            TINYPY_REGVM_MUSTTAIL return (gx)->value(pex, self, (gx)->parent_frame, (gx)->parent_R, pip,        \
                                                     (gx)->parent_inst, (gx)->parent_ipbase);     \
        pex->gen_back = REG_GEN_SUSPENDED;                                                         \
        TINYPY_REGVM_MUSTTAIL return (gx)->back(pex, self, (gx)->parent_frame, (gx)->parent_R, pip,             \
                                                (gx)->parent_inst, (gx)->parent_ipbase);          \
    } while(0)

REG_COLD_BEGIN(gen_yield)
REG_HANDLER_BODY
#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
    RegGenExec* const gx = ex->gen;
    Generator* const suspended = gx->generator;
    /* Inside a try region (tinypy_generator_suspended): the collector has
     * to know of it, the first time out of line. */
    if(TINYPY_REGVM_UNLIKELY(suspended->own.exc_stack.length != 0)) {
        suspended->stamp = ++self->suspend_clock;
        if(TINYPY_REGVM_UNLIKELY(!suspended->finalizable)) REG_GOTO(gen_yield_try);
    }
    REG_GEN_YIELD_BACK(gx, suspended);
    }
#else
    c11__unreachable();
#endif
REG_HANDLER_END

REG_COLD_BEGIN(gen_yield_try)
REG_HANDLER_BODY
#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
    RegGenExec* const gx = ex->gen;
    Generator* const suspended = gx->generator;
    tinypy_generator_register(suspended);
    REG_GEN_YIELD_BACK(gx, suspended);
    }
#else
    c11__unreachable();
#endif
REG_HANDLER_END
#undef REG_GEN_YIELD_BACK

REG_HANDLER_BEGIN(YIELD_RESUME)
REG_HANDLES(RBC_YIELD_RESUME)
REG_HANDLER_BODY
#if !TINYPY_REGVM_DISPATCH_TAILCALL
    /* (The tail-call entries of code the JIT may compile run yield_resume_jit
     * in its place: reg_tc_entries_build.) */
    if(TINYPY_REGVM_UNLIKELY(REG_JIT_ACTIVE)) REG_GOTO(yield_resume_jit);
#endif
    R[A] = *resume->sent;
    py_newnone(resume->sent);
#if TINYPY_REGVM_DISPATCH_TAILCALL
    /* A `yield` that ends a loop body is followed by the jump back: taken
     * here, one dispatch less on every resumption (not when every
     * instruction is stepped: the jump is one). */
    if(RBC_OP(nip->inst) == RBC_JUMP && !slow_checks) {
        ip = nip;
        inst = ip->inst;
        here++;
        REG_BRANCH_REL(RBC_SBX(inst));
    }
#endif
    REG_DISPATCH_NEXT();
REG_HANDLER_END

/*
 * YIELD_RESUME of code the JIT may compile (RegCode::no_jit): the tail-call
 * entries run it in place of YIELD_RESUME (reg_tc_entries_build), the loop
 * modes come here from it while the JIT is on, so that code the JIT never
 * sees resumes without asking. A compiled generator goes on in native code
 * where the yield left it, when that is an entry of its code (reg_jit_resume),
 * else as YIELD_RESUME does.
 */
REG_COLD_BEGIN(yield_resume_jit)
REG_HANDLER_BODY
    R[A] = *resume->sent;
    py_newnone(resume->sent);
    if(REG_JIT_ACTIVE && rc->function_jit_state == (uint8_t)REG_JIT_COMPILED) {
        FrameResult _jit_result;
        int32_t _target = here + 1;
        if(reg_jit_resume(self, frame, rc, here + 1, &_target, &_jit_result)) return _jit_result;
        if(_target != here + 1) {
            REG_JUMP_ABS(_target);
            REG_DISPATCH_NEXT();
        }
    }
#if TINYPY_REGVM_DISPATCH_TAILCALL
    if(RBC_OP(nip->inst) == RBC_JUMP && !slow_checks) {
        ip = nip;
        inst = ip->inst;
        here++;
        REG_BRANCH_REL(RBC_SBX(inst));
    }
#endif
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(GET_AWAITABLE)
REG_HANDLES(RBC_GET_AWAITABLE)
REG_HANDLER_BODY
    /* A coroutine, or the step of an async generator GET_ANEXT left here, is
     * driven by the AWAIT that follows without a driver object
     * (tinypy_is_direct). */
    if(R[B].type == tp_coroutine) {
        tinypy_direct_new(&R[A], &R[B]);
        REG_DISPATCH_NEXT();
    }
    if(tinypy_is_direct(&R[B])) {
        R[A] = R[B];
        REG_DISPATCH_NEXT();
    }
    REG_SYNC_IP();
    if(!tinypy_getawaitable(&R[B])) REG_FAIL();
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(AWAIT)
REG_HANDLES(RBC_AWAIT)
REG_HANDLER_BODY
    {
    /* A coroutine or an async generator's step, not thrown into: it runs
     * inside this activation (REG_GEN_ENTER). */
    if(tinypy_is_direct(&R[A]) && (REG_GEN_BACK != 0 || !resume->throwing)) REG_GOTO(gen_await);
    /* `yield from` a generator, likewise. */
    if(R[A].type == tp_generator && (REG_GEN_BACK != 0 || !resume->throwing)) REG_GOTO(gen_delegate);
    REG_SYNC_IP();
    bool throwing = resume->throwing;
    resume->throwing = false;
    int result = tinypy_resume_iterator(&R[A], resume->sent, throwing);
    py_newnone(resume->sent);
    if(result < 0) REG_FAIL();
    if(result) {
        /* The delegate suspended: resume by re-entering this AWAIT. */
        resume->pc = here;
        resume->yielded = false;
        REG_LEAVE(RES_YIELD);
    }
    R[A] = self->last_retval;
    if(py_isnil(&R[A])) py_newnone(&R[A]);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

/*
 * One step of `async for` over an async generator (reg_async_for_step: this
 * is the handler of its BEGIN_TRY): the generator runs inside this
 * activation, its value goes straight to the loop's register and the body
 * follows; when it ends, so does the loop. No try region is entered, no
 * awaitable made, no StopAsyncIteration raised. Anything else (another kind
 * of iterator, one already awaited, tracing) runs the instructions as they
 * are, and a step that suspends inside the generator or fails is handed to
 * them at their AWAIT, in the state they would have been in.
 */
REG_COLD_BEGIN(async_for)
REG_HANDLER_BODY
#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
    /* Nothing here calls: no frame is set up on the way through. */
    if(TINYPY_REGVM_UNLIKELY(ex->gen_back != 0)) REG_GOTO(async_for_back);
    py_TValue* const iterator = &R[RBC_B(ip[1].inst)];
    if(TINYPY_REGVM_UNLIKELY(iterator->type != tp_async_generator)) REG_GOTO(BEGIN_TRY);
    PyObject* const object = (PyObject*)iterator->_obj;
    Generator* const stepped = Generator__of(object);
    if(TINYPY_REGVM_UNLIKELY(stepped->awaited || !stepped->run_ready || !reg_gen_enterable(ex, self, stepped, NULL)))
        REG_GOTO(async_for_cold);
    RegGenSwitch to;
    frame->ip = ip[3].source; /* the AWAIT's */
    stepped->awaited = true;
    reg_gen_switch(ex, self, frame, R, ip, inst, ipbase, object, stepped, NULL, REG_HNAME(async_for_back),
                   REG_HNAME(async_for_value), &to);
    TINYPY_REGVM_MUSTTAIL return to.ip->fn(to.ex, self, to.frame, to.R, to.ip, to.ip->inst, to.ipbase);
    }
#else
    c11__unreachable();
#endif
REG_HANDLER_END

/* Not on the way above: a generator never run this way yet is prepared and
 * the step taken again; anything else runs the instructions as they are. */
REG_COLD_BEGIN(async_for_cold)
REG_HANDLER_BODY
#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
    PyObject* const object = (PyObject*)R[RBC_B(ip[1].inst)]._obj;
    Generator* const stepped = Generator__of(object);
    if(!stepped->awaited && !stepped->run_ready && reg_gen_enterable(ex, self, stepped, NULL) &&
       reg_gen_prepare(stepped, object))
        REG_GOTO(async_for);
    REG_GOTO(BEGIN_TRY);
    }
#else
    c11__unreachable();
#endif
REG_HANDLER_END

/* What the generator of a step left with, when that was not a plain YIELD. */
REG_COLD_BEGIN(async_for_back)
REG_HANDLER_BODY
#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
    const RegBytecode anext = ip[1].inst;
    py_TValue* const iterator = &R[RBC_B(anext)];
    Generator* const stepped = Generator__of((PyObject*)iterator->_obj);
    const int res = reg_gen_outcome(ex);
    if(res == 1 && stepped->yielded) REG_GOTO(async_for_value);
    if(res == 0) {
        /* Exhausted: where END_ASYNC_FOR goes. */
        stepped->awaited = false;
        const RegEntry* const end = ip + RBC_SBX(inst) + 1;
        nip = end + RBC_SBX(end->inst);
        REG_DISPATCH_NEXT();
    }
    /* Suspended inside, or failed: the unfused instructions take over at
     * their AWAIT, with the try region entered and the awaitable started. */
    Frame__begin_try(frame, here + RBC_SBX(inst));
    tinypy_direct_new(&R[RBC_A(anext)], iterator);
    R[RBC_A(anext)].extra = 1;
    R[RBC_A(ip[2].inst)] = R[RBC_A(anext)];
    here += 3;
    if(res < 0) {
        stepped->awaited = false;
        REG_FAIL();
    }
    resume->pc = here;
    resume->yielded = false;
    return RES_YIELD;
    }
#else
    c11__unreachable();
#endif
REG_HANDLER_END

/* The generator of the step yielded: its value into the loop's register (and
 * on into the loop variable when the body starts by storing it), then the
 * body. */
REG_COLD_BEGIN(async_for_value)
REG_HANDLER_BODY
#if TINYPY_REGVM_DISPATCH_TAILCALL
    {
    Generator__of((PyObject*)R[RBC_B(ip[1].inst)]._obj)->awaited = false;
    py_TValue* const item = &R[RBC_A(ip[5].inst)];
    *item = self->last_retval;
    if(TINYPY_REGVM_UNLIKELY(py_isnil(item))) py_newnone(item);
    nip = ip + 6 + RBC_SBX(ip[6].inst);
    const RegBytecode first = nip->inst;
    if(RBC_OP(first) == RBC_MOVE && RBC_B(first) == RBC_A(ip[5].inst)) {
        R[RBC_A(first)] = *item;
        nip++;
    }
    REG_DISPATCH_NEXT();
    }
#else
    c11__unreachable();
#endif
REG_HANDLER_END

/* FOR_GENERATOR over a generator: entered here, and re-entered with what it
 * left with (RegExec::gen_back). */
REG_COLD_BEGIN(gen_for)
REG_HANDLER_BODY
    {
    int res;
    if(REG_GEN_BACK != 0) {
        res = REG_GEN_OUTCOME();
    } else {
        REG_SYNC_IP();
        runtime_sites[here].misses = 0;
        REG_GEN_ENTER((PyObject*)R[A]._obj, NULL, gen_for, REG_GEN_KIND_FOR, (void)0);
        res = generator__iternext(&R[A]);
    }
    if(res < 0) REG_FAIL();
    if(REG_PROFILING) RegProfile__record_branch(rc, here, res == 0);
    if(res) {
        R[A + 1] = self->last_retval;
        REG_FOR_UNPACK_ITEM();
    } else {
        REG_BRANCH_REL(RBC_SBX(inst));
    }
    REG_DISPATCH_NEXT();
    }
REG_HANDLER_END

/* `yield from` a generator: it runs inside this activation; each value it
 * yields suspends this frame in turn, at this instruction. */
REG_COLD_BEGIN(gen_delegate)
REG_HANDLER_BODY
    {
    int res;
    if(REG_GEN_BACK != 0) {
        res = REG_GEN_OUTCOME();
    } else {
        REG_SYNC_IP();
        REG_GEN_ENTER((PyObject*)R[A]._obj, resume->sent, gen_delegate, REG_GEN_KIND_DELEGATE,
                      py_newnone(resume->sent));
        res = tinypy_resume_iterator(&R[A], resume->sent, false);
        py_newnone(resume->sent);
    }
    if(res < 0) REG_FAIL();
    if(res) {
        resume->pc = here;
        resume->yielded = false;
        REG_LEAVE(RES_YIELD);
    }
    R[A] = self->last_retval;
    if(py_isnil(&R[A])) py_newnone(&R[A]);
    REG_DISPATCH_NEXT();
    }
REG_HANDLER_END

/* AWAIT of the direct form (tinypy_is_direct): the coroutine or the async
 * generator's step runs inside this activation; what follows is
 * tinypy_direct_await() around that. */
REG_COLD_BEGIN(gen_await)
REG_HANDLER_BODY
    {
    PyObject* const source = (PyObject*)R[A]._obj;
    Generator* const awaited = Generator__of(source);
    const bool asyncgen = source->type == tp_async_generator;
    int res;
    if(REG_GEN_BACK != 0) {
        res = REG_GEN_OUTCOME();
    } else {
        REG_SYNC_IP();
        if(tinypy_direct_begin(&R[A], resume->sent) < 0) REG_FAIL();
        REG_GEN_ENTER(source, resume->sent, gen_await, REG_GEN_KIND_AWAIT, py_newnone(resume->sent));
        /* Not here: the ordinary way (the driver's state is in the value). */
        res = tinypy_resume_iterator(&R[A], resume->sent, false);
        py_newnone(resume->sent);
        if(res < 0) REG_FAIL();
        if(res) {
            resume->pc = here;
            resume->yielded = false;
            REG_LEAVE(RES_YIELD);
        }
        R[A] = self->last_retval;
        if(py_isnil(&R[A])) py_newnone(&R[A]);
        REG_DISPATCH_NEXT();
    }
    if(res == 1 && (!asyncgen || !awaited->yielded)) {
        /* It awaits something itself: so does this frame. */
        resume->pc = here;
        resume->yielded = false;
        REG_LEAVE(RES_YIELD);
    }
    awaited->awaited = false;
    if(res < 0) REG_FAIL();
    if(asyncgen && res == 0) {
        py_exception(tp_StopAsyncIteration, "");
        REG_FAIL();
    }
    R[A] = self->last_retval;
    if(py_isnil(&R[A])) py_newnone(&R[A]);
    REG_DISPATCH_NEXT();
    }
REG_HANDLER_END

REG_HANDLER_BEGIN(GET_AITER)
REG_HANDLES(RBC_GET_AITER)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_get_aiter(self, &R[A], &R[B])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(GET_ANEXT)
REG_HANDLES(RBC_GET_ANEXT)
REG_HANDLER_BODY
    if(R[B].type == tp_async_generator) {
        tinypy_direct_new(&R[A], &R[B]); /* its __anext__(), not made: see GET_AWAITABLE */
        REG_DISPATCH_NEXT();
    }
    REG_SYNC_IP();
    if(!reg_get_anext(self, &R[A], &R[B])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(END_ASYNC_FOR)
REG_HANDLES(RBC_END_ASYNC_FOR)
REG_HANDLER_BODY
    {
    FrameExcInfo* info = Frame__top_exc_info(frame);
    assert(info != NULL && !py_isnil(&info->exc));
    if(!py_isinstance(&info->exc, tp_StopAsyncIteration)) {
        self->unhandled_exc = info->exc;
        VM__pop_exc_info(self, frame);
        REG_UNWIND();
    }
    VM__pop_exc_info(self, frame);
    REG_SET_NEXT_FROM_HERE(RBC_SBX(inst));
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(ASYNC_WITH_ENTER)
REG_HANDLES(RBC_ASYNC_WITH_ENTER)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_async_with_enter(self, &R[A], &R[B], C != 0)) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(ASYNC_WITH_EXIT)
REG_HANDLES(RBC_ASYNC_WITH_EXIT)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_async_with_exit(self, frame, frame_limit, &R[A], B != 0)) REG_FAIL();
    REG_DISPATCH_NEXT();

/*************** module, class body and exec/eval code ***************/
REG_HANDLER_END

REG_HANDLER_BEGIN(PRINT_EXPR)
REG_HANDLES(RBC_PRINT_EXPR)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_print_expr(self, &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_NAME)
REG_HANDLES(RBC_LOAD_NAME)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_load_name(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_NAME)
REG_HANDLES(RBC_STORE_NAME)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_store_name(frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(DELETE_NAME)
REG_HANDLES(RBC_DELETE_NAME)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_delete_name(frame, REG_NAMES[RBC_BX(inst)])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(LOAD_CLASS_GLOBAL)
REG_HANDLES(RBC_LOAD_CLASS_GLOBAL)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_load_class_global(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(IMPORT_PATH)
REG_HANDLES(RBC_IMPORT_PATH)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_import_path(self, (py_Ref)&REG_CONSTS[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(IMPORT_STAR)
REG_HANDLES(RBC_IMPORT_STAR)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_import_star(frame, &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(BEGIN_CLASS)
REG_HANDLES(RBC_BEGIN_CLASS)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_begin_class(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(END_CLASS)
REG_HANDLES(RBC_END_CLASS)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_end_class(self, frame, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(STORE_CLASS_ATTR)
REG_HANDLES(RBC_STORE_CLASS_ATTR)
REG_HANDLER_BODY
    c11__rtassert(self->curr_class != NULL);
    /* R[A] can be a function, classmethod or custom decorator. */
    py_setdict(self->curr_class, REG_NAMES[RBC_BX(inst)], &R[A]);
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(ADD_CLASS_ANNOTATION)
REG_HANDLES(RBC_ADD_CLASS_ANNOTATION)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_add_class_annotation(self, REG_NAMES[RBC_BX(inst)], &R[A])) REG_FAIL();
    REG_DISPATCH_NEXT();

/*************** sets, star arguments, with ***************/
REG_HANDLER_END

REG_HANDLER_BEGIN(BUILD_SET)
REG_HANDLES(RBC_BUILD_SET)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_build_set(self, frame_limit, &R[A], &R[B], C)) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(SET_ADD)
REG_HANDLES(RBC_SET_ADD)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_set_add(self, frame_limit, &R[A], &R[B])) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(UNARY_STAR)
REG_HANDLES(RBC_UNARY_STAR)
REG_HANDLER_BODY
    {
    py_TValue value = R[B];
    if(TINYPY_REGVM_UNLIKELY(C == 1 && value.type != tp_list && value.type != tp_tuple)) {
        REG_SYNC_IP();
        if(!reg_star_iterable(self, frame_limit, &R[B])) REG_FAIL();
        value = self->last_retval;
    } else if(TINYPY_REGVM_UNLIKELY(C == 2 && value.type != tp_dict)) {
        REG_SYNC_IP();
        if(!reg_star_mapping(self, frame_limit, &R[B])) REG_FAIL();
        value = self->last_retval;
    }
    int* level = py_newobject(&R[A], tp_star_wrapper, 1, sizeof(int));
    *level = C;
    py_setslot(&R[A], 0, &value);
    REG_DISPATCH_NEXT();
}
REG_HANDLER_END

REG_HANDLER_BEGIN(CALL_VARGS)
REG_HANDLES(RBC_CALL_VARGS)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_exec_call_vargs(self, R, frame_limit, A, B, C)) REG_FAIL();
    if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self) && !slow_checks)) REG_ENTER_SLOW_MODE();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(WITH_ENTER)
REG_HANDLES(RBC_WITH_ENTER)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_with_call(self, frame_limit, &R[B], __enter__)) REG_FAIL();
    R[A] = self->last_retval;
    REG_DISPATCH_NEXT();
REG_HANDLER_END

REG_HANDLER_BEGIN(WITH_EXIT)
REG_HANDLES(RBC_WITH_EXIT)
REG_HANDLER_BODY
    REG_SYNC_IP();
    if(!reg_with_call(self, frame_limit, &R[A], __exit__)) REG_FAIL();
    REG_DISPATCH_NEXT();
REG_HANDLER_END

/*
 * A backedge that has work to do (REG_BRANCH_REL): the next instruction is
 * already the target; REG_LOAD_BRANCH_HERE() restores the branching one and
 * (tail-call mode) the target. Collect when
 * the heap asks for it, then let the JIT enter native code or profile the loop.
 */
REG_COLD_BEGIN(backedge)
REG_HANDLER_BODY
    REG_LOAD_BRANCH_HERE();
    if(TINYPY_REGVM_UNLIKELY(REG_GC_DUE())) {
        frame->ip = source_ip[here];
        ManagedHeap__collect_hint(&self->heap);
    }
    if(REG_JIT_ACTIVE) {
        FrameResult _jit_result;
        int32_t _target = REG_NEXT_INDEX();
        bool _exhausted = false;
        if(reg_handle_backedge(self, frame, REG_DECL, rc, here, _target, &_target, &_jit_result, &_exhausted))
            return _jit_result;
        REG_JUMP_ABS(_target);
        if(TINYPY_REGVM_UNLIKELY(_exhausted)) REG_JIT_OFF(); /* nothing left to enter natively here */
        if(TINYPY_REGVM_UNLIKELY(reg_slow_checks(self))) {
            REG_ENTER_SLOW_MODE();
        } else REG_REFRESH_PROFILE();
    }
    REG_DISPATCH_NEXT();
REG_HANDLER_END

#if TINYPY_REGVM_DISPATCH_TAILCALL
/*
 * Instruction replication (perf.h TINYPY_REGVM_REPLICAS): extra copies of the
 * hot handlers, handed out by instruction position (regvm.c reg_tc_copy), so
 * that the indirect branch ending each copy has fewer distinct targets to
 * predict. Tail-call mode only: the loop modes dispatch on the opcode.
 */
#define REG_REPLICA_SET(K)                                                                         \
    REG_MOVE_HANDLER(MOVE_r##K)                                                                    \
    REG_LOAD_CONST_HANDLER(LOAD_CONST_r##K)                                                        \
    REG_LOAD_I16_HANDLER(LOAD_I16_r##K)                                                            \
    REG_LOAD_NONE_HANDLER(LOAD_NONE_r##K)                                                          \
    REG_JUMP_HANDLER(JUMP_r##K)                                                                    \
    REG_FOR_RANGE_HANDLER(FOR_RANGE_r##K)                                                          \
    REG_FOR_LIST_HANDLER(FOR_LIST_r##K)                                                            \
    REG_FOR_TUPLE_HANDLER(FOR_TUPLE_r##K)                                                          \
    REG_CMP_BRANCH_HANDLER(CMP_BRANCH_r##K)                                                        \
    REG_CMP_I8_BRANCH_HANDLER(CMP_I8_BRANCH_r##K)                                                  \
    REG_LOAD_SUBSCR_HANDLER(LOAD_SUBSCR_r##K)                                                      \
    REG_LIST_APPEND_HANDLER(LIST_APPEND_r##K)                                                      \
    REG_NOT_HANDLER(NOT_r##K)                                                                      \
    REG_GET_ITER_HANDLER(GET_ITER_r##K)                                                            \
    REG_RETURN_HANDLER(RETURN_r##K)                                                                \
    REG_BINARY_SPEC_HANDLER(ADD_INT_r##K, RBC_ADD_INT)                                             \
    REG_BINARY_SPEC_HANDLER(SUB_INT_r##K, RBC_SUB_INT)                                             \
    REG_BINARY_SPEC_HANDLER(MUL_INT_r##K, RBC_MUL_INT)                                             \
    REG_BINARY_SPEC_HANDLER(ADD_NUM_r##K, RBC_ADD_NUM)                                             \
    REG_BINARY_SPEC_HANDLER(SUB_NUM_r##K, RBC_SUB_NUM)                                             \
    REG_BINARY_SPEC_HANDLER(MUL_NUM_r##K, RBC_MUL_NUM)                                             \
    REG_BINARY_SPEC_HANDLER(CMP_LT_INT_r##K, RBC_CMP_LT_INT)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_LE_INT_r##K, RBC_CMP_LE_INT)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_EQ_INT_r##K, RBC_CMP_EQ_INT)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_NE_INT_r##K, RBC_CMP_NE_INT)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_GT_INT_r##K, RBC_CMP_GT_INT)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_GE_INT_r##K, RBC_CMP_GE_INT)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_LT_NUM_r##K, RBC_CMP_LT_NUM)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_LE_NUM_r##K, RBC_CMP_LE_NUM)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_EQ_NUM_r##K, RBC_CMP_EQ_NUM)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_NE_NUM_r##K, RBC_CMP_NE_NUM)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_GT_NUM_r##K, RBC_CMP_GT_NUM)                                       \
    REG_BINARY_SPEC_HANDLER(CMP_GE_NUM_r##K, RBC_CMP_GE_NUM)                                       \
    REG_I8_HANDLER(ADD_I8_r##K, RBC_ADD_I8)                                                        \
    REG_I8_HANDLER(SUB_I8_r##K, RBC_SUB_I8)                                                        \
    REG_I8_HANDLER(MUL_I8_r##K, RBC_MUL_I8)                                                        \
    REG_I8_HANDLER(CMP_LT_I8_r##K, RBC_CMP_LT_I8)                                                  \
    REG_I8_HANDLER(CMP_LE_I8_r##K, RBC_CMP_LE_I8)                                                  \
    REG_I8_HANDLER(CMP_EQ_I8_r##K, RBC_CMP_EQ_I8)                                                  \
    REG_I8_HANDLER(CMP_NE_I8_r##K, RBC_CMP_NE_I8)                                                  \
    REG_I8_HANDLER(CMP_GT_I8_r##K, RBC_CMP_GT_I8)                                                  \
    REG_I8_HANDLER(CMP_GE_I8_r##K, RBC_CMP_GE_I8)                                                  \
    REG_JUMP_IF_HANDLER(JUMP_IF_FALSE_r##K, RBC_JUMP_IF_FALSE)                                     \
    REG_JUMP_IF_HANDLER(JUMP_IF_TRUE_r##K, RBC_JUMP_IF_TRUE)                                       \
    REG_JUMP_IF_HANDLER(JUMP_IF_TRUE_OR_POP_r##K, RBC_JUMP_IF_TRUE_OR_POP)                         \
    REG_JUMP_IF_HANDLER(JUMP_IF_FALSE_OR_POP_r##K, RBC_JUMP_IF_FALSE_OR_POP)                       \
    REG_IS_HANDLER(IS_r##K, RBC_IS)                                                                \
    REG_IS_HANDLER(IS_NOT_r##K, RBC_IS_NOT)
#if TINYPY_REGVM_REPLICAS >= 2
REG_REPLICA_SET(1)
#endif
#if TINYPY_REGVM_REPLICAS >= 3
REG_REPLICA_SET(2)
#endif
#if TINYPY_REGVM_REPLICAS >= 4
REG_REPLICA_SET(3)
#endif
#undef REG_REPLICA_SET
#endif

