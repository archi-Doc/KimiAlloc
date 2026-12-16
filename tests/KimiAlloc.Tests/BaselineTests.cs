using Xunit;

namespace KimiAlloc.Tests;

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
