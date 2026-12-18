/* Translate only effect-free, single-line regions. All other Python
 * instructions are barriers until the full frontend has migrated to HIR. */
static bool hir_instruction(const CodeObject* co, PyHirSourceHeader bc,
                            PyHirInstruction* out) {
    out->arg = bc.immediate;
    switch((Opcode)bc.opcode) {
        case OP_LOAD_CONST:
            if(bc.immediate >= co->consts.length) return false;
            out->op = PY_HIR_LITERAL;
            return true;
        case OP_LOAD_SMALL_INT:
        case OP_LOAD_NONE:
        case OP_LOAD_TRUE:
        case OP_LOAD_FALSE:
        case OP_LOAD_ELLIPSIS: out->op = PY_HIR_LITERAL; return true;
        case OP_BUILD_TUPLE: out->op = PY_HIR_TUPLE; return true;
        case OP_BUILD_LIST: out->op = PY_HIR_LIST; return true;
        case OP_UNPACK_SEQUENCE: out->op = PY_HIR_UNPACK; return true;
        case OP_POP_TOP: out->op = PY_HIR_DROP; return true;
        case OP_DUP_TOP: out->op = PY_HIR_DUP; return true;
        case OP_DUP_TOP_TWO: out->op = PY_HIR_DUP_TWO; return true;
        case OP_ROT_TWO: out->op = PY_HIR_SWAP; return true;
        case OP_ROT_THREE: out->op = PY_HIR_ROTATE_THREE; return true;
        default: return false;
    }
}

static RegBytecode hir_literal_word(PyHirSourceHeader bc, uint16_t dst) {
    switch((Opcode)bc.opcode) {
        case OP_LOAD_CONST: return RBC_ABX(RBC_LOAD_CONST, dst, bc.immediate);
        case OP_LOAD_SMALL_INT: return RBC_ASBX(RBC_LOAD_I16, dst, (int16_t)bc.immediate);
        case OP_LOAD_NONE: return RBC_ABC(RBC_LOAD_NONE, dst, 0, 0);
        case OP_LOAD_TRUE: return RBC_ABC(RBC_LOAD_BOOL, dst, 1, 0);
        case OP_LOAD_FALSE: return RBC_ABC(RBC_LOAD_BOOL, dst, 0, 0);
        case OP_LOAD_ELLIPSIS: return RBC_ABC(RBC_LOAD_ELLIPSIS, dst, 0, 0);
        default: c11__unreachable();
    }
    return RBC_ABC(RBC_NOP, 0, 0, 0);
}

#if !TINYPY_HIR_REQUIRE_DIRECT
/* Return zero without modifying the builder on a rejected region, the
 * number of consumed legacy instructions on success, or -1 on emission
 * failure. Preserve the existing source IPs and register-bytecode ABI. */
static int32_t try_lower_hir_region(RegBuilder* b,
                                    int32_t ip, int32_t n) {
    if(ip + 1 >= n || b->vdepth < 0 || b->vdepth > (int32_t)PY_HIR_MAX_STACK ||
       PyHirSource__count(b->co) < n) return 0;
    PyHirInstruction first, second;
    if(!hir_instruction(b->co, PyHirSource__header(b->co, ip), &first) ||
       (first.op != PY_HIR_LITERAL && first.op != PY_HIR_TUPLE && first.op != PY_HIR_LIST) ||
       !hir_instruction(b->co, PyHirSource__header(b->co, ip + 1), &second)) return 0;
    /* The common case is a literal followed by an effectful instruction.
     * Avoid building any HIR unless the window contains a possible reduction. */

    PyHirInstruction instructions[PY_HIR_MAX_INSTRUCTIONS];
    uint16_t count = 0;
    bool may_reduce = false;
    for(int32_t at = ip; at < n && count < PY_HIR_MAX_INSTRUCTIONS; ++at) {
        if((at != ip && b->analysis.leader[at]) ||
           b->analysis.depth[at] == PY_HIR_DEPTH_UNKNOWN ||
           !PyHirSource__same_location(b->co, at, ip) ||
           !hir_instruction(b->co, PyHirSource__header(b->co, at), &instructions[count])) break;
        const PyHirOpcode op = instructions[count++].op;
        if(op == PY_HIR_DROP || op == PY_HIR_UNPACK) may_reduce = true;
    }
    if(count < 2 || !may_reduce) return 0;

    PyHirPlan plan;
    if(!PyHir__plan(instructions, count, (uint16_t)b->vdepth, &plan) ||
       (!plan.eliminated_allocations && !plan.eliminated_literals) ||
       b->analysis.depth[ip + count] != plan.output_count) return 0;

    /* Each surviving literal and each projected mutable entry register needs
     * at most one new register. Existing temporaries remain immutable while
     * live on the virtual stack. Retain all entry temporaries until copies finish.
     * Resource exhaustion falls back before any mutation or emission. */
    bool literals[PY_HIR_MAX_INSTRUCTIONS] = {false};
    bool snapshots[PY_HIR_MAX_STACK] = {false};
    uint16_t input_regs[PY_HIR_MAX_STACK];
    uint16_t literal_regs[PY_HIR_MAX_INSTRUCTIONS];
    uint16_t snapshot_regs[PY_HIR_MAX_STACK];
    memcpy(input_regs, b->vstack, (size_t)b->vdepth * sizeof(uint16_t));
    unsigned needed = 0;
    for(uint16_t i = 0; i < plan.output_count; ++i) {
        const PyHirOutput* output = &plan.outputs[i];
        if(output->kind == PY_HIR_OUTPUT_LITERAL) {
            if(!literals[output->index]) { literals[output->index] = true; ++needed; }
        } else if(output->snapshot && input_regs[output->index] < b->alloc_base &&
                  !snapshots[output->index]) {
            snapshots[output->index] = true;
            ++needed;
        }
    }
    unsigned free_temps = 0;
    for(uint32_t reg = b->alloc_base; reg < REG_MAX_REGISTERS; ++reg)
        if(!temp_is_busy(b, reg)) ++free_temps;
    if(needed > free_temps) return 0;

    /* Do not erase the only executable instruction on a source line. A
     * previous instruction is an anchor only if every path entering this
     * region has already executed it (no intervening basic-block entry). */
    if(needed == 0) {
        if(b->out->source_ip.length == 0 || b->analysis.leader[ip]) return 0;
        const int32_t anchor = c11__getitem(int32_t, &b->out->source_ip,
                                          b->out->source_ip.length - 1);
        if(anchor < 0 || anchor >= ip || ip - anchor > (int32_t)PY_HIR_MAX_INSTRUCTIONS ||
           !PyHirSource__same_location(b->co, anchor, ip)) return 0;
        for(int32_t at = anchor + 1; at <= ip; ++at)
            if(b->analysis.leader[at]) return 0;
    }

    /* Literal definitions keep their original source location. No operation
     * in the region calls Python or mutates a local. Snapshot projections
     * into distinct temporaries so later stores cannot change unpacked values. */
    const int32_t entry_reg_pc = b->out->code.length;
    for(uint16_t i = 0; i < count; ++i) {
        if(!literals[i]) continue;
        b->source_ip = ip + i;
        if(!alloc_temp(b, &literal_regs[i]) ||
           !emit_def(b, hir_literal_word(PyHirSource__header(b->co, ip + i), literal_regs[i]), literal_regs[i], false))
            return -1;
    }
    b->source_ip = ip + count - 1;
    for(int32_t i = 0; i < b->vdepth; ++i) {
        if(!snapshots[i]) continue;
        if(!alloc_temp(b, &snapshot_regs[i]) || !emit_move(b, snapshot_regs[i], input_regs[i]))
            return -1;
    }
    for(uint16_t i = 0; i < plan.output_count; ++i) {
        const PyHirOutput* output = &plan.outputs[i];
        b->vstack[i] = output->kind == PY_HIR_OUTPUT_LITERAL ? literal_regs[output->index]
                     : snapshots[output->index] && output->snapshot ? snapshot_regs[output->index]
                     : input_regs[output->index];
    }
    b->vdepth = plan.output_count;
    for(uint16_t i = 0; i < count; ++i) b->source_to_reg[ip + i] = entry_reg_pc;
    b->last_def_retargetable = false;
    reset_temps(b);
    return count;
}

#endif /* compatibility emitter */
