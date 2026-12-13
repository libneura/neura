// W3 in the same pinned Tomcat transport as W1.
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Set;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.regex.Pattern;

public final class TomcatFanout extends HttpServlet {
    private static final long LIMIT_NS = Duration.ofMillis(80).toNanos();
    private static final Pattern KEY = Pattern.compile("0|[1-9][0-9]{0,5}");
    private static final Set<String> MODES = Set.of("/ok", "/fail", "/slow", "/mixed", "/corrupt");
    private final int[] ports;
    private final HttpClient http = HttpClient.newBuilder().version(HttpClient.Version.HTTP_1_1)
            .followRedirects(HttpClient.Redirect.NEVER).build();

    TomcatFanout(int[] ports) {
        this.ports = ports;
    }

    private String downstream(String mode, int key, int branch, long deadline) throws InterruptedException {
        long left = deadline - System.nanoTime();
        if (left <= 0) return "";
        var req = HttpRequest.newBuilder(URI.create("http://127.0.0.1:" + ports[branch] + mode + "?" + key))
                .timeout(Duration.ofNanos(left)).GET().build();
        try {
            // Only the explicit trusted fixture ports are allowed. They return tiny fixed-size bodies.
            var reply = http.send(req, HttpResponse.BodyHandlers.ofString(StandardCharsets.UTF_8));
            String value = reply.body();
            return reply.statusCode() == 200 && value.equals(Integer.toString(key * 3 + branch)) ? value : "";
        } catch (IOException failure) {
            return "";
        }
    }

    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        String mode = req.getRequestURI();
        String raw = req.getQueryString();
        if (!Thread.currentThread().isVirtual()) {
            answer(resp, 500, "{\"error\":\"configuration\"}");
            return;
        }
        if (!req.getMethod().equals("GET") || !MODES.contains(mode) || raw == null || !KEY.matcher(raw).matches()) {
            answer(resp, 400, "{\"error\":\"invalid\"}");
            return;
        }
        int key = Integer.parseInt(raw);
        long deadline = System.nanoTime() + LIMIT_NS;
        String[] values = new String[3];
        boolean expired = false;
        try (var tasks = Executors.newVirtualThreadPerTaskExecutor()) {
            var pending = new ArrayList<Future<String>>(3);
            try {
                for (int branch = 0; branch < 3; branch++) {
                    int index = branch;
                    pending.add(tasks.submit(() -> downstream(mode, key, index, deadline)));
                }
                for (int branch = 0; branch < 3; branch++) {
                    long left = deadline - System.nanoTime();
                    if (left <= 0) throw new TimeoutException();
                    values[branch] = pending.get(branch).get(left, TimeUnit.NANOSECONDS);
                }
            } catch (TimeoutException timeout) {
                expired = true;
            } catch (ExecutionException failure) {
                answer(resp, 500, "{\"error\":\"configuration\"}");
                return;
            } catch (InterruptedException stopped) {
                Thread.currentThread().interrupt();
                answer(resp, 500, "{\"error\":\"configuration\"}");
                return;
            } finally {
                for (var item : pending) if (!item.isDone()) item.cancel(true);
            }
        }
        if (expired || System.nanoTime() - deadline >= 0) {
            answer(resp, 504, "{\"error\":\"deadline\"}");
        } else if (values[0].isEmpty() || values[1].isEmpty() || values[2].isEmpty()) {
            answer(resp, 502, "{\"error\":\"downstream\"}");
        } else {
            answer(resp, 200, "{\"key\":" + key + ",\"values\":[" + String.join(",", values) + "]}");
        }
    }

    private static void answer(HttpServletResponse resp, int status, String text) throws IOException {
        byte[] body = text.getBytes(StandardCharsets.UTF_8);
        resp.setStatus(status);
        resp.setContentType("application/json");
        resp.setContentLength(body.length);
        resp.getOutputStream().write(body);
    }

    static TomcatFanout fromPorts(String[] args, int offset) {
        int[] ports = new int[3];
        for (int i = 0; i < 3; i++) {
            ports[i] = Integer.parseInt(args[offset + i]);
            if (ports[i] < 1 || ports[i] > 65535) throw new IllegalArgumentException("invalid fixture port");
        }
        return new TomcatFanout(ports);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 7) throw new IllegalArgumentException("port maxConnections backlog instance port0 port1 port2");
        TomcatInfo.run(fromPorts(args, 4), "/*", args);
    }
}
