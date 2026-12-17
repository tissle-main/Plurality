#pragma once

#include <stdarg.h>

/*
 * Formatted output to the kernel log. Supports %c %s %d %i %u %x %X %p %%, the length modifiers l, ll, z,
 * a field width and the 0 flag (for example %016lx)
 */
__attribute__((format(printf, 1, 2))) void kprintf(const char *format, ...);
void kvprintf(const char *format, va_list arguments);

/* Prints the message and stops this CPU */
__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *format, ...);
