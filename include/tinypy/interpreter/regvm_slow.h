#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "tinypy/interpreter/regbytecode.h"
#include "tinypy/interpreter/vm.h"

#ifdef __cplusplus
extern "C" {
#endif

py_Name RegVM__inplace_name(RegOpcode op);
bool RegVM__slow_inplace(RegOpcode op, py_Ref out, py_Ref lhs, py_Ref rhs);
bool RegVM__slow_binary(RegOpcode op, py_Ref out, py_Ref lhs, py_Ref rhs);
int RegVM__quick_equal(py_Ref lhs, py_Ref rhs);
bool RegVM__slow_contains(py_Ref out, py_Ref container, py_Ref needle, bool invert);
bool RegVM__slow_build_imag(VM* self, py_Ref out, py_Ref value);
bool RegVM__slow_build_string(VM* self, py_Ref out, py_Ref begin, uint8_t count);
bool RegVM__slow_unpack_sequence(py_Ref src, py_Ref dst, uint8_t expected);
bool RegVM__slow_unpack_ex(py_Ref src, py_Ref dst, uint8_t prefix, uint8_t suffix);
bool RegVM__slow_match_pattern(py_Ref subject, py_Ref recipe, py_Ref out);
/* Record `frame` at source_ip in the in-flight exception's traceback, then unwind it. */
FrameResult RegVM__slow_error(VM* self, py_Frame* frame, int32_t source_ip);
/* Pop the top frame `frame` with an exception in flight (already in its traceback). */
FrameResult RegVM__unwind_frame(VM* self, py_Frame* frame);

#ifdef __cplusplus
}  // extern "C"
#endif
