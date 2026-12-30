#ifndef TRACE_SUBMISSION_H
#define TRACE_SUBMISSION_H
#include <stddef.h>
#include <stdint.h>

#include "kepler.h"
const char *video_class_name(uint32_t cls);
void submission_snapshot(uint32_t status);
void submission_after_map(uint32_t status);
void submission_ioctl(uint32_t branch, uint32_t nr, const uint8_t *out, size_t size,
                      const uint8_t *params, size_t params_size);
void submission_mmap(int32_t fd, void *addr, size_t length);
void submission_close(int32_t fd);
void submission_unmap(const void *addr, size_t length);
#endif
