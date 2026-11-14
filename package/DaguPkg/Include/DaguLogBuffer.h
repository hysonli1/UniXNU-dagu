/** @file Debug log buffer shared by DaguDebugLib and DaguLogDxe. */
#ifndef DAGU_LOG_BUFFER_H_
#define DAGU_LOG_BUFFER_H_

#include <Uefi.h>

#define DAGU_LOG_MAGIC  0x47414C44u /* DLAG */

typedef struct {
  UINT32    Magic;
  UINT32    Size;
  UINT32    Used;
  UINT32    Reserved;
} DAGU_LOG_HEADER;

#endif
