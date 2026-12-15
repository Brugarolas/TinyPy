#pragma once

/* Compiler-owned tuple recipes consumed by MATCH_PATTERN. */
typedef enum PkPatternKind {
    PK_PATTERN_VALUE,
    PK_PATTERN_CAPTURE,
    PK_PATTERN_WILDCARD,
    PK_PATTERN_SEQUENCE,
    PK_PATTERN_MAPPING,
    PK_PATTERN_AS,
    PK_PATTERN_SINGLETON,
} PkPatternKind;
