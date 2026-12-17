#pragma once

#include <stdarg.h>
#include <stddef.h>

/*
 * Formatted output. Conversions: %c %s %d %i %u %x %X %p %%. Flags: '-' (left-justify), '#' (0x before hexadecimal),
 * '0' (zero padding). Width as a number or '*'; precision ('.N' or '.*') limits %s. Length modifiers: l, ll, z.
 * Not synchronized between CPUs yet: lines may mix once several CPUs print (stage 6)
 */

/* To the kernel log (serial port) */
__attribute__((format(printf, 1, 2))) void kprintf(const char *text, ...);
void kvprintf(const char *text, va_list arguments);

/*
 * To a buffer, always terminated with zero if capacity > 0. Returns the length the whole output would have,
 * like snprintf: a result >= capacity means it was cut
 */
__attribute__((format(printf, 3, 4))) size_t ksnprintf(char *buffer, size_t capacity, const char *text, ...);
size_t kvsnprintf(char *buffer, size_t capacity, const char *text, va_list arguments);

/* kprintf without the lock that keeps CPUs apart: for panics and exception dumps, which must print anyway */
__attribute__((format(printf, 1, 2))) void kprintf_panic(const char *text, ...);

/* Prints the message and stops this CPU */
__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *text, ...);
