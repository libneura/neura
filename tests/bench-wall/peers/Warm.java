// Calls the unmodified ../java fixtures; cold launches use each actual main.
import java.util.function.IntFunction;

public final class Warm {
    public static void main(String[] args) {
        IntFunction<String> run = switch (args[0]) {
            case "binary-trees" -> BinaryTrees::workload;
            case "closures" -> Closures::workload;
            case "collatz" -> Collatz::workload;
            case "dispatch" -> Dispatch::workload;
            case "fannkuch" -> Fannkuch::workload;
            case "hash-map" -> HashMap::workload;
            case "mandelbrot" -> Mandelbrot::workload;
            case "matrix-multiply" -> MatrixMultiply::workload;
            case "nbody" -> NBody::workload;
            case "object-churn" -> ObjectChurn::workload;
            case "parse-results" -> ParseResults::workload;
            case "sha256" -> Sha256::workload;
            case "sieve" -> Sieve::workload;
            case "sort" -> Sort::workload;
            case "spectral-norm" -> SpectralNorm::workload;
            case "string-building" -> StringBuilding::workload;
            case "text-split" -> TextSplit::workload;
            default -> throw new IllegalArgumentException("Unknown workload");
        };
        int n = Integer.parseInt(args[1]);
        int warmups = Integer.parseInt(args[2]);
        int samples = Integer.parseInt(args[3]);
        if (warmups < 1 || samples < 1) {
            throw new IllegalArgumentException("Positive warmup and sample counts required");
        }
        String expected = null;
        for (int i = 0; i < warmups + samples; i++) {
            long start = System.nanoTime();
            String result = run.apply(n);
            long elapsed = System.nanoTime() - start;
            if (expected == null) expected = result;
            if (!result.equals(expected)) throw new AssertionError("Warmed workload output changed");
            if (i >= warmups) System.err.println("sample " + elapsed / 1e9);
        }
        System.out.print(expected);
    }
}
