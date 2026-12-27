/* zstddeclib.c is zstd 1.5.7's decoder in one file (build/single_file_libs), BSD: LICENSE.zstd. This gives it the few things it wants from a C library */
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseMemoryLib.h>
#include <limits.h>
#include <stddef.h>
STATIC VOID *PoolAlloc (UINTN Size) { VOID *P; return EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, Size, &P)) ? NULL : P; }
STATIC VOID PoolFree (VOID *P) { if (P) gBS->FreePool (P); }
STATIC VOID *ZeroAlloc (UINTN Size) { VOID *P = PoolAlloc (Size); if (P) SetMem (P, Size, 0); return P; }
#undef RETURN_ERROR
#undef BIT0
#undef BIT1
#undef BIT4
#undef BIT5
#undef BIT6
#undef BIT7
#define ZSTD_DEPS_COMMON
#define ZSTD_memcpy(d,s,l)  CopyMem ((d),(s),(l))
#define ZSTD_memmove(d,s,l) CopyMem ((d),(s),(l))
#define ZSTD_memset(p,v,l)  SetMem ((p),(l),(UINT8)(v))
#define ZSTD_DEPS_MALLOC
#define ZSTD_malloc(s) PoolAlloc (s)
#define ZSTD_calloc(n,s) ZeroAlloc ((n)*(s))
#define ZSTD_free(p) PoolFree (p)
#pragma GCC diagnostic ignored "-Wunused-function"
#include "zstddeclib.c"
