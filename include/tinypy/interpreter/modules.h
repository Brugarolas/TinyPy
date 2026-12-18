#pragma once

void tinypy__add_module_os();
void tinypy__add_module_sys();
void tinypy__add_module_io();

void tinypy__add_module_math();
void tinypy__add_module_dis();
void tinypy__add_module_random();
void tinypy__add_module_json();
void tinypy__add_module_gc();
void tinypy__add_module_time();
void tinypy__add_module_easing();
void tinypy__add_module_traceback();
void tinypy__add_module_enum();
void tinypy__add_module_inspect();
void tinypy__add_module_pickle();
void tinypy__add_module_base64();
void tinypy__add_module_importlib();
void tinypy__add_module_unicodedata();

void tinypy__add_module_stdc();
void tinypy__add_module_vmath();
void tinypy__add_module_array2d();

void tinypy__add_module_tinypy();

#ifdef TINYPY_BUILD_MODULE_PERIPHERY
void py__add_module_periphery();
#else
#define py__add_module_periphery()
#endif
