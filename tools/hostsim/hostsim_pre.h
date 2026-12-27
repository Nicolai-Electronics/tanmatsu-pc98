/*
 * hostsim_pre.h - force-included before port/compiler.h in the host build (see Makefile).
 *
 * port/compiler.h maps sigsetjmp()/siglongjmp() of the core to setjmp()/longjmp(). glibc defines
 * sigsetjmp as a macro, which makes that a redefinition (a warning in every file). Including the header
 * first and dropping glibc's macro leaves the mapping of compiler.h as the only definition.
 */
#pragma once
#include <setjmp.h>
#undef sigsetjmp
