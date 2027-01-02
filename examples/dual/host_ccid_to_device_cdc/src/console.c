#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "tusb.h"
#include "console.h"

int console_printf(const char* format, ...) {
  char buffer[256];
  va_list args;
  va_start(args, format);
  int len = vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  return tud_cdc_write(buffer, len);
}

int console_println(const char* format, ...) {
  char buffer[256];
  va_list args;
  va_start(args, format);
  int len = vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  int l = tud_cdc_write(buffer, len);
  int m = tud_cdc_write("\r\n", 2);
  return l + m;
}

int console_printbuf(const uint8_t* buffer, const size_t size, const size_t offset, const char* prefix) {
  int l = 0;
  for (size_t i = 0; i < size; i++) {
    if (i % 16 == 0) { l += console_printf("%s %03u:", prefix, i); }
    l += console_printf(" %02x", buffer[offset + i]);
    if (i % 16 == 15 || i == size-1) { l += tud_cdc_write("\r\n", 2); }
  }
  return l;
}