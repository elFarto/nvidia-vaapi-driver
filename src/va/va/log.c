#include "log.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static FILE* log_file;
static pthread_once_t log_once = PTHREAD_ONCE_INIT;
static _Atomic nv_log_level log_level = NV_LOG_WARN;

static const char* log_level_name(nv_log_level level) {
   switch (level) {
      case NV_LOG_ERROR:
         return "error";
      case NV_LOG_WARN:
         return "warn";
      case NV_LOG_INFO:
         return "info";
      case NV_LOG_DEBUG:
         return "debug";
      case NV_LOG_NONE:
      default:
         return "none";
   }
}

static nv_log_level parse_log_level(const char* value) {
   if (!value || !*value) {
      return NV_LOG_WARN;
   }
   if (strcasecmp(value, "0") == 0 || strcasecmp(value, "none") == 0 || strcasecmp(value, "off") == 0) {
      return NV_LOG_NONE;
   }
   if (strcasecmp(value, "1") == 0 || strcasecmp(value, "all") == 0 || strcasecmp(value, "verbose") == 0) {
      return NV_LOG_DEBUG;
   }
   if (strcasecmp(value, "error") == 0) {
      return NV_LOG_ERROR;
   }
   if (strcasecmp(value, "warn") == 0 || strcasecmp(value, "warning") == 0) {
      return NV_LOG_WARN;
   }
   if (strcasecmp(value, "info") == 0) {
      return NV_LOG_INFO;
   }
   if (strcasecmp(value, "debug") == 0) {
      return NV_LOG_DEBUG;
   }
   return NV_LOG_WARN;
}

static void log_configure(void) {
   const char* value = getenv("NVD_LOG");
   nv_log_level level = parse_log_level(value);
   if (value && strchr(value, '/')) {
      log_file = fopen(value, "ae");
      if (log_file) {
         level = NV_LOG_DEBUG;
      } else {
         fprintf(stderr, "nv-va: cannot open log file '%s': %m\n", value);
      }
   }
   atomic_store_explicit(&log_level, level, memory_order_relaxed);
}

__attribute__((destructor)) static void log_close(void) {
   if (log_file) {
      fclose(log_file);
   }
}

void nv_log_init(void) {
   pthread_once(&log_once, log_configure);
}

bool nv_log_enabled(nv_log_level level) {
   nv_log_init();
   return level != NV_LOG_NONE && (int32_t)level <= (int32_t)atomic_load_explicit(&log_level, memory_order_relaxed);
}

void nv_log_write(nv_log_level level, const char* function, const char* format, ...) {
   nv_log_init();
   FILE* out = log_file ? log_file : stderr;
   va_list args;
   va_start(args, format);
   flockfile(out);
   fprintf(out, "nv-va: %s: %s: ", log_level_name(level), function ? function : "?");
   vfprintf(out, format, args);
   fputc('\n', out);
   if (log_file) {
      fflush(out);
   }
   funlockfile(out);
   va_end(args);
}
