#pragma once

#include "tinypy/tinypy.h"

#if TINYPY_ENABLE_OS

void dap_waitforattach(const char* hostname, unsigned short port);
int dap_status();
void dap_exceptionbreakpoint(py_Ref exc);
void dap_exit(int code);

#endif  // TINYPY_ENABLE_OS
