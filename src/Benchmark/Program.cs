using System.Diagnostics;
using System.Globalization;
using System.Security.Cryptography;

CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
int rounds = 5;
if (args.Length > 3 || (args.Length > 0 && (!int.TryParse(args[0], out rounds) || rounds < 1)))
{
    Console.Error.WriteLine("Usage: Benchmark [positive round count] [allocator,...] [workload,...]");
    return 2;
}

// A repeated allocator is measured again under its own label, which shows the noise.
string[] names = args.Length > 1 ? args[1].Split(',') : ["Baseline"];
var allocators = names.Select((name, i) => new Allocator(
    names[..i].Contains(name) ? $"{name}#{names[..i].Count(x => x == name) + 1}" : name, WorkerPath(name))).ToArray();
foreach (var allocator in allocators)
{
    if (!File.Exists(allocator.Worker))
    {
        Console.Error.WriteLine($"{allocator.Worker} is missing. Build it with -p:Allocator=<name>.");
        return 2;
    }
}

// The baseline may only be called by one thread at a time, so it skips the workloads marked as parallel.
string[][] listed = Run(allocators[0], "--list").Split(Environment.NewLine, StringSplitOptions.RemoveEmptyEntries).Select(x => x.Split(' ')).ToArray();
string[] cases = listed.Select(x => x[0]).ToArray();
string[] parallel = listed.Where(x => x.Length > 1).Select(x => x[0]).ToArray();
if (args.Length > 2)
{
    string[] wanted = args[2].Split(',');
    if (wanted.Except(cases).FirstOrDefault() is { } unknown)
    {
        Console.Error.WriteLine($"Unknown workload {unknown}");
        return 2;
    }

    cases = cases.Where(wanted.Contains).ToArray();
}

string output = Path.GetFullPath($"artifacts/benchmarks/{DateTime.UtcNow:yyyyMMdd-HHmmss-fff}");
Directory.CreateDirectory(output);
using var csv = new StreamWriter(Path.Combine(output, "runs.csv")) { AutoFlush = true };
csv.WriteLine("Round,Allocator,Workload,Pairs,NsPerPair,PeakCommitBytes,RetainedPrivateDeltaBytes,InitialPrivateBytes");
Console.WriteLine(output);
using (var metadata = new StreamWriter(Path.Combine(output, "environment.txt")))
{
    metadata.WriteLine(Environment.OSVersion);
    metadata.WriteLine(Environment.GetEnvironmentVariable("PROCESSOR_IDENTIFIER"));
    metadata.WriteLine($"Rounds {rounds}");
    foreach (var allocator in allocators)
    {
        foreach (string file in new[] { "Worker.exe", "KimiAlloc.Native.dll", "Benchmark.dll" })
        {
            using var stream = File.OpenRead(Path.Combine(Path.GetDirectoryName(allocator.Worker)!, file));
            metadata.WriteLine($"{allocator.Label} {file} {Convert.ToHexString(SHA256.HashData(stream))}");
        }
    }
}

// The workload and the allocator that start a round both rotate, so that neither always runs first.
var results = new Dictionary<(string Case, string Label), List<(double Time, long Peak, long Retained)>>();
for (int r = 0; r < rounds; ++r)
{
    for (int i = 0; i < cases.Length; ++i)
    {
        string name = cases[(r + i) % cases.Length];
        for (int a = 0; a < allocators.Length; ++a)
        {
            var allocator = allocators[(r + a) % allocators.Length];
            if (allocator.IsBaseline && parallel.Contains(name))
                continue;
            string line = Run(allocator, name);
            csv.WriteLine($"{r + 1},{allocator.Label},{name},{line}");
            string[] fields = line.Split(',');
            if (!results.TryGetValue((name, allocator.Label), out var rows))
                results[(name, allocator.Label)] = rows = [];
            rows.Add((double.Parse(fields[1]), long.Parse(fields[2]), long.Parse(fields[3])));
        }
    }
}

Console.WriteLine($"{"Workload",-22} {"Allocator",-14} {"ns/pair",10} {"min",10} {"max",10} {"Peak MiB",10} {"Retained +MiB",14}");
foreach (string name in cases)
{
    foreach (var allocator in allocators)
    {
        if (!results.TryGetValue((name, allocator.Label), out var rows))
            continue;
        double peak = Median(rows.Select(x => x.Peak / 1048576.0));
        double retained = Median(rows.Select(x => x.Retained / 1048576.0));
        Console.WriteLine($"{name,-22} {allocator.Label,-14} {Median(rows.Select(x => x.Time)),10:F2} {rows.Min(x => x.Time),10:F2} {rows.Max(x => x.Time),10:F2} {peak,10:F2} {retained,14:F2}");
    }
}
return 0;

static double Median(IEnumerable<double> values)
{
    var sorted = values.Order().ToArray();
    return (sorted[(sorted.Length - 1) / 2] + sorted[sorted.Length / 2]) / 2;
}

// bin/<allocator>/<configuration>/<framework>, beside this program's own output.
static string WorkerPath(string allocator)
{
    var framework = new DirectoryInfo(Path.TrimEndingDirectorySeparator(AppContext.BaseDirectory));
    var configuration = framework.Parent!;
    return Path.Combine(configuration.Parent!.Parent!.FullName, allocator, configuration.Name, framework.Name, "Worker.exe");
}

static string Run(Allocator allocator, string name)
{
    using var process = Process.Start(new ProcessStartInfo(allocator.Worker)
    {
        UseShellExecute = false,
        RedirectStandardOutput = true,
        ArgumentList = { name },
    })!;
    string output = process.StandardOutput.ReadToEnd().Trim();
    process.WaitForExit();
    if (process.ExitCode != 0 || output.Length == 0)
        throw new InvalidOperationException($"{allocator.Label} {name} failed ({process.ExitCode})");
    return output;
}

internal sealed record Allocator(string Label, string Worker)
{
    public bool IsBaseline => Label.Split('#')[0] == "Baseline";
}
