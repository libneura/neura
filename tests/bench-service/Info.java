// JDK 21+ loopback contract fixture for tests/server/fixtures/test-server.nra.
// Not a competitive Java reference server.
import com.sun.net.httpserver.HttpExchange;
import com.sun.net.httpserver.HttpServer;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.nio.charset.StandardCharsets;
import java.util.HexFormat;
import java.util.concurrent.Executors;
import java.util.concurrent.ThreadLocalRandom;
import java.util.concurrent.atomic.AtomicInteger;

public final class Info {
    private static final AtomicInteger sequence = new AtomicInteger();
    private static final String prefix = HexFormat.of().toHexDigits(ThreadLocalRandom.current().nextLong());

    private static void info(HttpExchange exchange) throws IOException {
        try (exchange) {
            String query = exchange.getRequestURI().getRawQuery();
            String method = exchange.getRequestMethod();
            if (!Thread.currentThread().isVirtual()) {
                exchange.sendResponseHeaders(500, -1);
                return;
            }
            // Only the controlled numeric W1 query can be interpolated without escaping.
            if (!method.equals("GET") || !exchange.getRequestURI().getRawPath().equals("/info")
                    || query == null || !query.matches("n=[0-9]{1,9}")) {
                exchange.sendResponseHeaders(400, -1);
                return;
            }
            String peer = exchange.getRemoteAddress().getAddress().getHostAddress();
            String id = prefix + "-" + HexFormat.of().toHexDigits(sequence.incrementAndGet());
            byte[] body = ("{\"method\":\"" + method + "\",\"query\":\"" + query
                    + "\",\"client\":\"" + peer + "\",\"id\":\"" + id + "\"}")
                    .getBytes(StandardCharsets.UTF_8);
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
