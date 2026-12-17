#pragma once
#include <stddef.h>
#include <stdint.h>

// Single process-wide heap. With Baseline, serialize access, including calls made through .NET. The thread cache candidates need none of this.
#ifdef __cplusplus
extern "C" {
#endif

// Returns a 16-byte aligned block or NULL. Size 0 requests the smallest block.
__declspec(dllimport) void *kimi_alloc(size_t bytes);

// Pass NULL or a live result of kimi_alloc exactly once. Returns -1 or a Win32 error.
__declspec(dllimport) int64_t kimi_free(void *block);

#ifdef __cplusplus
}
#endif
