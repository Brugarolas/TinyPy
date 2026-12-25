#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Committed private memory of the process (diagnostics); 0 when unknown. */
size_t c11_process_commit_bytes(void);

/* Logical processors available to the process (at least 1). */
int c11_cpu_count(void);

/* Highest address of the calling thread's stack; false when unknown. */
bool c11_thread_stack_top(void** top);
/* Its lowest address as well (what the thread may grow down to). */
bool c11_thread_stack_range(void** low, void** top);
