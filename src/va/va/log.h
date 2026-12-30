#ifndef NV_VA_LOG_H
#define NV_VA_LOG_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

typedef enum nv_log_level {
   NV_LOG_NONE,
   NV_LOG_ERROR,
   NV_LOG_WARN,
   NV_LOG_INFO,
   NV_LOG_DEBUG,
} nv_log_level;

void nv_log_init(void);
bool nv_log_enabled(nv_log_level level);
void nv_log_write(nv_log_level level, const char* function, const char* format, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#define NV_LOG(level, ...)                             \
   do {                                                \
      if (nv_log_enabled(level)) {                     \
         nv_log_write((level), __func__, __VA_ARGS__); \
      }                                                \
   } while (0)

#endif
