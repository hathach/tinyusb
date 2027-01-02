#pragma once

int console_printf(const char* format, ...);
int console_println(const char* format, ...);
int console_printbuf(const uint8_t* buffer, const size_t size, const size_t offset, const char* prefix);
