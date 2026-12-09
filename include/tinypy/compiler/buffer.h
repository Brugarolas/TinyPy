#pragma once

#include "tinypy/compiler/arena.h"
#include "tinypy/common/str.h"

typedef struct FrontendBuffer {
    FrontendArena* arena;
    c11_vector data;
} FrontendBuffer;

static inline void FrontendBuffer__ctor(FrontendBuffer* buffer, FrontendArena* arena) {
    buffer->arena = arena;
    c11_vector__ctor(&buffer->data, sizeof(char));
    FrontendArena__reserve(arena, &buffer->data, (int)sizeof(c11_string) + 64);
    buffer->data.length = (int)sizeof(c11_string);
}

static inline void FrontendBuffer__write_char(FrontendBuffer* buffer, char value) {
    FrontendArena__push(char, buffer->arena, &buffer->data, value);
}

static inline void FrontendBuffer__write_sv(FrontendBuffer* buffer, c11_sv value) {
    if(value.size <= 0) return;
    if(value.size > INT_MAX - buffer->data.length)
        c11__abort("frontend buffer: size overflow");
    int required = buffer->data.length + value.size;
    if(required > buffer->data.capacity)
        FrontendArena__reserve(buffer->arena, &buffer->data, required);
    memcpy((char*)buffer->data.data + buffer->data.length, value.data, (size_t)value.size);
    buffer->data.length = required;
}

static inline c11_string* FrontendBuffer__submit(FrontendBuffer* buffer) {
    FrontendBuffer__write_char(buffer, '\0');
    c11_string* result = (c11_string*)buffer->data.data;
    result->size = buffer->data.length - (int)sizeof(c11_string) - 1;
    /* Most literals are short: return the unused reservation to the arena. */
    FrontendArena__shrink_last(buffer->arena, buffer->data.data, (size_t)buffer->data.capacity,
                               (size_t)buffer->data.length);
    buffer->data.capacity = buffer->data.length;
    return result;
}
