#pragma once
#include "tinypy/interpreter/frame.h"
typedef struct TraceInfo { void* func; } TraceInfo; typedef struct WatchdogInfo { long max_reset_time; } WatchdogInfo; typedef struct ValueStack { py_TValue* sp; py_TValue* end; } ValueStack;
struct RegJitHooks;
typedef struct ManagedHeap { int gc_threshold; int gc_counter; bool gc_enabled; } ManagedHeap; int ManagedHeap__collect_hint(ManagedHeap*);
typedef struct VM { py_Frame* top_frame; uint64_t type_version; py_GlobalRef builtins; py_TValue last_retval; py_TValue unhandled_exc; int recursion_depth; int max_recursion_depth; py_StackRef curr_class; py_StackRef curr_function; TraceInfo trace_info; WatchdogInfo watchdog_info; ValueStack stack; ManagedHeap heap; const struct RegJitHooks* regjit_hooks; void* regjit_userdata; } VM;
typedef enum FrameResult { RES_ERROR=0,RES_RETURN=1,RES_YIELD=3 } FrameResult;
FrameResult VM__run_top_frame(VM*); void VM__push_frame(VM*,py_Frame*); FrameResult VM__vectorcall(VM*,uint16_t,uint16_t); void VM__pop_frame(VM*); int tinypy_arrayview(py_Ref,py_TValue**); bool tinypy_loadmethod(py_StackRef,py_Name); bool tinypy_callmagic(py_Name,int,py_Ref); bool tinypy_format_object(VM*,py_Ref,c11_sv);
typedef struct Function { FuncDecl* decl; py_GlobalRef module; py_TValue globals; void* closure; PyObject* clazz; py_CFunction cfunc; } Function;
static inline void* py_touserdata(py_Ref x){ return x->_ptr; }
void Function__ctor(Function*,FuncDecl*,py_GlobalRef,py_Ref);
extern VM* tinypy_current_vm; void tinypy__object_new(void); /* stub py_CFunction signature */
