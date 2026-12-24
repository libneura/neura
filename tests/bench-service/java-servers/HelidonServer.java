// Service on Helidon 4: a virtual thread per connection.
import io.helidon.http.Header;
import io.helidon.http.HeaderNames;
import io.helidon.http.HeaderValues;
import io.helidon.webserver.WebServer;
import io.helidon.webserver.http.ServerRequest;
import io.helidon.webserver.http.ServerResponse;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.time.Duration;
import java.util.List;

public final class HelidonServer {
    private static final Header JSON = HeaderValues.createCached(HeaderNames.CONTENT_TYPE, "application/json");
    private static final Header OCTETS = HeaderValues.createCached(HeaderNames.CONTENT_TYPE, "application/octet-stream");

    private record Exchange(ServerRequest request, ServerResponse response) implements Service.Call {
        public String method() { return request.prologue().method().text(); }
        public String path() { return request.prologue().uriPath().rawPath(); }
        public String query() { return request.prologue().query().rawValue(); }
        public String peer() {
            return ((InetSocketAddress) request.remotePeer().address()).getAddress().getHostAddress();
        }
        public List<String> authorization() {
            return request.headers().contains(HeaderNames.AUTHORIZATION)
                    ? request.headers().get(HeaderNames.AUTHORIZATION).allValues() : List.of();
        }
        public InputStream body() {
            return request.content().hasEntity() ? request.content().inputStream() : InputStream.nullInputStream();
        }
        public void reply(int status, String challenge, byte[] json) {
            response.status(status);
            if (challenge != null) response.header("WWW-Authenticate", challenge);
            if (json == null) {
                response.send();
                return;
            }
            response.header(JSON);
            response.send(json);
        }
        public OutputStream stream() {
            response.status(200);
            response.header(OCTETS);
            return response.outputStream();
        }
    }

    public static void main(String[] args) throws Exception {
        String workload = System.getProperty("workload");
        var handler = Service.of(workload, args);
        var server = WebServer.builder().address(InetAddress.getByName("127.0.0.1")).port(Integer.parseInt(args[0]))
                .maxTcpConnections(Integer.parseInt(args[1])).backlog(Integer.parseInt(args[2]))
                .idleConnectionTimeout(Service.idle(workload)).idleConnectionPeriod(Duration.ofSeconds(1))
                .useNio(!workload.equals("w5"))  // without it one 8 KiB buffer less for each open connection
                .routing(routes -> routes.any((request, response) -> handler.handle(new Exchange(request, response))))
                .build().start();
        System.out.println("listening on http://127.0.0.1:" + server.port());
        Thread.currentThread().join();
    }
}
