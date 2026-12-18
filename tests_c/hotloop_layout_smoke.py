from pathlib import Path

root = Path(__file__).resolve().parents[1]
regvm = (root / "src/interpreter/regvm.c").read_text()
slow = (root / "src/interpreter/regvm_slow.c").read_text()

# The hot loop must not eagerly publish source IP on every dispatch anymore.
assert "        frame->ip = source_ip[here];\n\n        switch(op)" not in regvm
assert "#define REG_SYNC_IP()" in regvm
assert "RegVM__slow_error" in regvm
# The dispatch loop is reg_run(); VM__run_top_frame() and the call fast paths
# only validate the frame and enter it.
assert "static TINYPY_REGVM_HOT TINYPY_REGVM_ALIGN64 FrameResult reg_run(" in regvm
assert "FrameResult VM__run_top_frame(VM* self)" in regvm
assert "const int32_t code_length = rc->code.length;" in regvm
assert "RegRuntimeSite* runtime_sites = (RegRuntimeSite*)rc->runtime_sites.data;" in regvm
assert "TINYPY_REGVM_ASSUME((unsigned)op < RBC__COUNT);" in regvm
# JIT entry/backedge routing is on with the JIT attached (unless the body is
# never compiled or tracing is active), but per-op profiling only runs while the
# code is still cold (shared RegVM/JIT profile).
assert "bool jit_enabled = self->regjit_hooks != NULL && !rc->no_jit && !slow_checks;" in regvm
assert "bool profile_enabled = jit_enabled && rc->function_jit_state == (uint8_t)REG_JIT_COLD;" in regvm

# Slow semantic helpers live in a separate translation unit so the main dispatch
# body can stay smaller under LTO/PGO and cold/noinline attributes.
for name in (
    "RegVM__slow_binary",
    "RegVM__slow_contains",
    "RegVM__slow_build_imag",
    "RegVM__slow_build_string",
    "RegVM__slow_unpack_sequence",
    "RegVM__slow_unpack_ex",
    "RegVM__slow_error",
):
    assert name in slow
assert "TINYPY_CEVAL_COLD" in slow

print("hotloop layout smoke: ok")
