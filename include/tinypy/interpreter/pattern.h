#pragma once

/* Compiler-owned tuple recipes consumed by MATCH_PATTERN. */
typedef enum PkPatternKind {
    TINYPY_PATTERN_VALUE,
    TINYPY_PATTERN_CAPTURE,
    TINYPY_PATTERN_WILDCARD,
    TINYPY_PATTERN_SEQUENCE,
    TINYPY_PATTERN_MAPPING,
    TINYPY_PATTERN_AS,
    TINYPY_PATTERN_SINGLETON,
    TINYPY_PATTERN_OR,    /* (kind, -1, alternatives...) */
    TINYPY_PATTERN_CLASS, /* (kind, positional count, class, patterns..., then name, pattern...) */
} PkPatternKind;
