// Run the original C# fixtures without downloading a benchmark framework.
using System.Diagnostics;

Func<int, string> run = args[0] switch
{
    "binary-trees" => BinaryTrees.Run,
    "closures" => Closures.Run,
    "collatz" => Collatz.Run,
    "dispatch" => Dispatch.Run,
    "fannkuch" => Fannkuch.Run,
    "hash-map" => HashMap.Run,
    "mandelbrot" => Mandelbrot.Run,
    "matrix-multiply" => MatrixMultiply.Run,
    "nbody" => NBody.Run,
    "object-churn" => ObjectChurn.Run,
    "parse-results" => ParseResults.Run,
    "sha256" => Sha256.Run,
    "sieve" => Sieve.Run,
    "sort" => Sort.Run,
    "spectral-norm" => SpectralNorm.Run,
    "string-building" => StringBuilding.Run,
    "text-split" => TextSplit.Run,
    _ => throw new ArgumentException("Unknown workload"),
};
int n = int.Parse(args[1]);
if (args.Length == 2)
{
    Console.Write(run(n));
    return;
}
int warmups = int.Parse(args[2]);
int samples = int.Parse(args[3]);
if (warmups < 1 || samples < 1)
    throw new ArgumentException("Positive warmup and sample counts required");
string? expected = null;
for (int i = 0; i < warmups + samples; i++)
{
    long start = Stopwatch.GetTimestamp();
    string result = run(n);
    TimeSpan elapsed = Stopwatch.GetElapsedTime(start);
    expected ??= result;
    if (expected != result)
        throw new InvalidDataException("Warmed workload output changed");
    if (i >= warmups)
        Console.Error.WriteLine($"sample {elapsed.TotalSeconds:R}");
}
Console.Write(expected);
