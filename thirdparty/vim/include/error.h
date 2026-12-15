// Salsola's <error.h> defines a function-like UNUSED(expr) outside its
// include guard; once is enough for vim.h's own UNUSED to replace it.
#ifndef VIM_PORT_ERROR_H
#define VIM_PORT_ERROR_H
#include_next <error.h>
#endif
