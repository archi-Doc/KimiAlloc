using System.ComponentModel;
using System.Runtime.InteropServices;

namespace KimiAlloc;

/// <summary>A single process-wide heap. Callers must serialize all allocations and releases if it is built with Baseline.</summary>
public static unsafe partial class Heap
{
    /// <summary>Returns a 16-byte aligned block, or null on failure. Zero requests the smallest block.</summary>
    [LibraryImport("KimiAlloc.Native", EntryPoint = "kimi_alloc")]
    public static partial void* Alloc(nuint bytes);

    /// <summary>Releases a live pointer returned by Alloc. Null is ignored.</summary>
    /// <exception cref="Win32Exception">Windows refused to release a page run.</exception>
    public static void Free(void* block)
    {
        long error = Release(block);
        if (error != -1)
            throw new Win32Exception((int)error);
    }

    [LibraryImport("KimiAlloc.Native", EntryPoint = "kimi_free")]
    private static partial long Release(void* block);
}
