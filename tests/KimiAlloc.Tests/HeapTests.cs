using Xunit;

[assembly: Xunit.v3.Parallelization(Mode = Xunit.Sdk.ParallelMode.None)]

namespace KimiAlloc.Tests;

public unsafe class HeapTests
{
    [Fact]
    public void EmptyAndOutOfRangeRequests()
    {
        Heap.Free(null);
        Assert.True(Heap.Alloc(nuint.MaxValue) == null);
        Assert.True(Heap.Alloc((nuint)nint.MaxValue + 1) == null);
        void* a = Heap.Alloc(0);
        void* b = Heap.Alloc(0);
        try
        {
            Assert.True(a != null && b != null && a != b);
            Assert.True((((nuint)a | (nuint)b) & 15) == 0);
        }
        finally
        {
            Heap.Free(a);
            Heap.Free(b);
        }
    }

    [Fact]
    public void LiveBlocksStayAlignedAndDisjointAcrossRegionAndPageBoundaries()
    {
        var sizes = new List<int> { 1, 8, 24, 56 };
        for (int size = 32; size <= 1 << 20; size *= 2)
            sizes.AddRange([size - 17, size - 16, size - 15, size]);

        // More than one region of live blocks, even when every free list was populated.
        sizes.AddRange(Enumerable.Repeat(262128, 10));
        var pointers = new nint[sizes.Count];
        try
        {
            for (int i = 0; i < sizes.Count; i++)
            {
                pointers[i] = (nint)Heap.Alloc((nuint)sizes[i]);
                Assert.NotEqual(0, pointers[i]);
                Assert.True((pointers[i] & 15) == 0);
                new Span<byte>((void*)pointers[i], sizes[i]).Fill((byte)(i + 1));
            }

            for (int i = 0; i < pointers.Length; i++)
            {
                var data = new ReadOnlySpan<byte>((void*)pointers[i], sizes[i]);
                Assert.Equal(-1, data.IndexOfAnyExcept((byte)(i + 1)));
            }
        }
        finally
        {
            foreach (nint p in pointers)
                Heap.Free((void*)p);
        }
    }

    [Fact]
    public void MixedLifetimesPreserveEveryByte()
    {
        var random = new Random(12345);
        var slots = new (nint Address, int Size, byte Tag)[128];
        try
        {
            for (int i = 0; i < 20000; i++)
            {
                ref var slot = ref slots[random.Next(slots.Length)];
                Check(slot);
                Heap.Free((void*)slot.Address);
                slot = default;
                int size = random.Next(1, 4097);
                byte tag = (byte)random.Next(1, 256);
                var p = Heap.Alloc((nuint)size);
                Assert.True(p != null);
                slot = ((nint)p, size, tag);
                new Span<byte>(p, size).Fill(tag);
            }

            foreach (var slot in slots)
                Check(slot);
        }
        finally
        {
            foreach (var slot in slots)
                Heap.Free((void*)slot.Address);
        }

        static void Check((nint Address, int Size, byte Tag) slot)
        {
            if (slot.Address != 0)
                Assert.Equal(-1, new ReadOnlySpan<byte>((void*)slot.Address, slot.Size).IndexOfAnyExcept(slot.Tag));
        }
    }
}

// These assertions describe the copied algorithm. Keep policy separate from public API guarantees.
public unsafe class BaselineTests
{
    [Theory]
    [InlineData(5)]
    [InlineData(6)]
    [InlineData(7)]
    [InlineData(8)]
    [InlineData(9)]
    [InlineData(10)]
    [InlineData(11)]
    [InlineData(12)]
    [InlineData(13)]
    [InlineData(14)]
    [InlineData(15)]
    [InlineData(16)]
    [InlineData(17)]
    [InlineData(18)]
    public void FreeListIsLifoAndStopsAtTheClassBoundary(int exponent)
    {
        nuint max = (1u << exponent) - 16;
        nuint min = exponent == 5 ? 1 : (1u << (exponent - 1)) - 15;
        void* first = Heap.Alloc(max);
        void* second = Heap.Alloc(min);
        Heap.Free(first);
        Heap.Free(second);
        void* larger = Heap.Alloc(max + 1);
        void* a = Heap.Alloc(max);
        void* b = Heap.Alloc(min);
        try
        {
            Assert.True(first != null && second != null && larger != null);
            Assert.True(larger != first && larger != second);
            Assert.True(a == second && b == first);
        }
        finally
        {
            Heap.Free(a);
            Heap.Free(b);
            Heap.Free(larger);
        }
    }

    [Fact]
    public void SamePageCountReusesTheSpareEvenAtOneMiB()
    {
        const nuint max = 1048576 - 16;
        void* original = Heap.Alloc(max);
        Heap.Free(original);
        void* smaller = Heap.Alloc(300 * 1024);
        void* sameRun = Heap.Alloc(max - 4095);
        try
        {
            Assert.True(original != null && smaller != null);
            Assert.True(smaller != original && sameRun == original);
        }
        finally
        {
            Heap.Free(smaller);
            Heap.Free(sameRun);
        }
    }
}
