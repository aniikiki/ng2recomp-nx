#pragma once
// GCC requires the alias attribute after the declarator, unlike Clang.
#define DEFINE_REX_FUNC(name) \
  extern "C" REX_FUNC(name) __attribute__((alias("__imp__" #name), weak, noinline)); \
  REX_EXTERN(__imp__##name)
#include "ng2_pch.h"
