// JDK 21+ loopback contract fixture for tests/server/fixtures/test-server.nra.
// Not a competitive Java reference server.
import com.sun.net.httpserver.HttpExchange;
import com.sun.net.httpserver.HttpServer;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.util.HexFormat;
import java.util.regex.Pattern;
import java.util.concurrent.Executors;
import java.util.concurrent.ThreadLocalRandom;
import java.util.concurrent.atomic.AtomicInteger;

public final class Info {
    private static final AtomicInteger sequence = new AtomicInteger();
    private static final String prefix = HexFormat.of().toHexDigits(ThreadLocalRandom.current().nextLong());

    private static final Pattern QUERY = Pattern.compile("n=[0-9]{1,9}");

    static boolean valid(String method, String path, String query) {
        // Only the controlled numeric W1 query can be interpolated without escaping.
        return method.equals("GET") && path.equals("/info") && query != null && QUERY.matcher(query).matches();
    }

    static byte[] body(String method, String query, String peer) {
        String id = prefix + "-" + HexFormat.of().toHexDigits(sequence.incrementAndGet());
        return ("{\"method\":\"" + method + "\",\"query\":\"" + query
                + "\",\"client\":\"" + peer + "\",\"id\":\"" + id + "\"}")
                .getBytes(StandardCharsets.UTF_8);
    }

    private static void info(HttpExchange exchange) throws IOException {
        try (exchange) {
            String query = exchange.getRequestURI().getRawQuery();
            String method = exchange.getRequestMethod();
            if (!Thread.currentThread().isVirtual()) {
                exchange.sendResponseHeaders(500, -1);
                return;
            }
            if (!valid(method, exchange.getRequestURI().getRawPath(), query)) {
                exchange.sendResponseHeaders(400, -1);
                return;
            }
            String peer = exchange.getRemoteAddress().getAddress().getHostAddress();
            byte[] body = body(method, query, peer);
            exchange.getResponseHeaders().set("Content-Type", "application/json");
            exchange.sendResponseHeaders(200, body.length);
            exchange.getResponseBody().write(body);
        }
    }

    public static void main(String[] args) throws IOException {
        int port = Integer.parseInt(args[0]);
        var server = HttpServer.create(new InetSocketAddress("127.0.0.1", port), 64);
        server.createContext("/info", Info::info);
        server.setExecutor(Executors.newVirtualThreadPerTaskExecutor());
        server.start();
        System.out.println("listening on http://127.0.0.1:" + server.getAddress().getPort());
    }
}
