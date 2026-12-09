#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Absolute UTF-8 path of the running executable; false when unknown. */
bool c11_executable_path(char* buffer, size_t size);
