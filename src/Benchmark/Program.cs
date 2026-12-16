using System.Diagnostics;
using System.Globalization;

CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
int rounds = 5;
if (args.Length > 1 || (args.Length == 1 && (!int.TryParse(args[0], out rounds) || rounds < 1)))
{
    Console.Error.WriteLine("Usage: Benchmark [positive round count]");
    return 2;
}

string[] cases = Run("--list").Split(Environment.NewLine, StringSplitOptions.RemoveEmptyEntries);
string output = Path.GetFullPath($"artifacts/benchmarks/{DateTime.UtcNow:yyyyMMdd-HHmmss-fff}");
Directory.CreateDirectory(output);
using var csv = new StreamWriter(Path.Combine(output, "runs.csv")) { AutoFlush = true };
csv.WriteLine("Round,Workload,Pairs,NsPerPair,PeakCommitBytes,RetainedPrivateDeltaBytes,InitialPrivateBytes");
Console.WriteLine(output);
using (var metadata = new StreamWriter(Path.Combine(output, "environment.txt")))
{
    metadata.WriteLine(Environment.OSVersion);
    metadata.WriteLine(Environment.GetEnvironmentVariable("PROCESSOR_IDENTIFIER"));
    metadata.WriteLine($"Rounds {rounds}");
    foreach (string file in new[] { "Worker.exe", "KimiAlloc.Native.dll", "Benchmark.dll" })
    {
        using var stream = File.OpenRead(Path.Combine(AppContext.BaseDirectory, file));
        metadata.WriteLine($"{file} {Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(stream))}");
    }
}
var results = cases.ToDictionary(name => name, _ => new List<(double Time, long Peak, long Retained)>());
for (int r = 0; r < rounds; ++r)
{
    for (int i = 0; i < cases.Length; ++i)
    {
        string name = cases[(r + i) % cases.Length];
        string line = Run(name);
        csv.WriteLine($"{r + 1},{name},{line}");
        string[] fields = line.Split(',');
        results[name].Add((double.Parse(fields[1]), long.Parse(fields[2]), long.Parse(fields[3])));
    }
}

Console.WriteLine($"{"Workload",-22} {"ns/pair",12} {"Peak MiB",12} {"Retained +MiB",15}");
foreach (var (name, rows) in results)
{
    double time = Median(rows.Select(x => x.Time));
    double peak = Median(rows.Select(x => x.Peak / 1048576.0));
    double retained = Median(rows.Select(x => x.Retained / 1048576.0));
    Console.WriteLine($"{name,-22} {time,12:F2} {peak,12:F2} {retained,15:F2}");
}
return 0;

static double Median(IEnumerable<double> values)
{
    var sorted = values.Order().ToArray();
    return (sorted[(sorted.Length - 1) / 2] + sorted[sorted.Length / 2]) / 2;
}

static string Run(string name)
{
    using var process = Process.Start(new ProcessStartInfo(Path.Combine(AppContext.BaseDirectory, "Worker.exe"))
    {
        UseShellExecute = false,
        RedirectStandardOutput = true,
        ArgumentList = { name },
    })!;
    string output = process.StandardOutput.ReadToEnd().Trim();
    process.WaitForExit();
    if (process.ExitCode != 0 || output.Length == 0)
        throw new InvalidOperationException($"Worker {name} failed ({process.ExitCode})");
    return output;
}
