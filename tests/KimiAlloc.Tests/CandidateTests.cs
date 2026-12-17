using System.Diagnostics;
using Xunit;

namespace KimiAlloc.Tests;

// The multithreaded candidates, with a page layer that counts and fails. Checks.c describes each check.
public class CandidateTests
{
    [Theory]
    [InlineData("sizes")]
    [InlineData("batches")]
    [InlineData("slab_limits")]
    [InlineData("mixed_refill")]
    [InlineData("recycled_pages")]
    [InlineData("borrow_all")]
    [InlineData("shards")]
    [InlineData("whole_pages")]
    [InlineData("kept", "1")]
    [InlineData("kept", "4")]
    [InlineData("kept", "5")]
    [InlineData("kept", "7")]
    [InlineData("kept_pages")]
    [InlineData("batch_count", "0")]
    [InlineData("batch_count", "1")]
    [InlineData("conserved", "64")]
    [InlineData("conserved", "800")]
    [InlineData("wait_for_medium")]
    [InlineData("handover")]
    [InlineData("inherited")]
    [InlineData("record_collisions")]
    [InlineData("other_shards")]
    [InlineData("medium_shards")]
    [InlineData("flow", "64", "1000000")]
    [InlineData("flow", "1000", "300000")]
    [InlineData("flow", "200000", "100000")]
    [InlineData("large_runs")]
    [InlineData("medium_halves")]
    [InlineData("no_pages")]
    [InlineData("no_release")]
    [InlineData("stress", "2", "100000")]
    [InlineData("stress", "8", "40000")]
    [InlineData("stress", "32", "10000")]
    public void Check(params string[] arguments)
    {
        Run(arguments);
    }

    // The order of a few instructions decides each run, so only many runs can show a mistake.
    [Theory]
    [InlineData("wait_for_pages")]
    [InlineData("wait_for_batch")]
    [InlineData("simultaneous_start")]
    public void CheckManyTimes(string name)
    {
        for (int i = 0; i < 200; ++i)
            Run(name);
    }

    private static void Run(params string[] arguments)
    {
        using var process = Process.Start(new ProcessStartInfo(Path.Combine(AppContext.BaseDirectory, "Checks.exe"), arguments)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
        })!;
        var output = process.StandardOutput.ReadToEndAsync(TestContext.Current.CancellationToken);
        if (!process.WaitForExit(120_000))
        {
            process.Kill();
            Assert.Fail($"{string.Join(' ', arguments)} did not end");
        }

        Assert.True(process.ExitCode == 0, $"{string.Join(' ', arguments)} exited with {process.ExitCode}: {output.Result}");
    }
}
