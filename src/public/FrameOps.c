#include "tinypy/interpreter/frame.h"
#include "tinypy/interpreter/regvm.h"
#include "tinypy/interpreter/jitbridge.h"
#include "tinypy/interpreter/vm.h"
#include "tinypy/interpreter/types.h"

const char* py_Frame_sourceloc(py_Frame* self, int* lineno) {
    SourceLocation loc = Frame__source_location(self);
    *lineno = loc.lineno;
    return loc.src->filename->data;
}

void py_Frame_newglobals(py_Frame* frame, py_OutRef out) {
    if(!frame) {
        tinypy_mappingproxy__namedict(out, tinypy_current_vm->main);
        return;
    }
    if(frame->globals->type == tp_module) {
        tinypy_mappingproxy__namedict(out, frame->globals);
    } else {
        *out = *frame->globals;  // dict
    }
}

void py_Frame_newlocals(py_Frame* frame, py_OutRef out) {
    /* Module frames (and outlined module loops) have no fast locals. */
    if(!frame || frame->co->is_outline) {
        py_newdict(out);
        return;
    }
    py_Ref written = NULL; /* names bound by exec'd code running on a function's locals */
    if(frame->is_locals_special) {
        switch(frame->locals->type) {
            case tp_locals:
                if(frame->locals->extra == TINYPY_LOCALS_OVERFLOW && !py_isnil(frame->locals - 2))
                    written = frame->locals - 2;
                frame = frame->locals->_ptr;
                break;
            case tp_dict: *out = *frame->locals; return;
            case tp_nil: py_newdict(out); return;
            default: c11__unreachable();
        }
    }
    /* Native code or scalar banks may hold scalar-replaced objects for this frame's locals. */
    RegJit__force_frame(tinypy_current_vm, frame);
    RegVM__force_frame(tinypy_current_vm, frame);
    FastLocals__to_dict(frame->locals, frame->co);
    py_assign(out, py_retval());
    if(written != NULL) (void)tinypy_dict_merge(out, written, true);
}

py_StackRef py_Frame_function(py_Frame* self) {
    if(self->is_locals_special) return NULL;
    assert(self->p0->type == tp_function);
    return self->p0;
}
