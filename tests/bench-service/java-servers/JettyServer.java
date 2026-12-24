// Service on Jetty 12 core: one selector, handlers on virtual threads.
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.nio.ByteBuffer;
import java.util.List;
import java.util.concurrent.Executors;
import org.eclipse.jetty.http.HttpHeader;
import org.eclipse.jetty.io.Content;
import org.eclipse.jetty.server.Handler;
import org.eclipse.jetty.server.HttpConfiguration;
import org.eclipse.jetty.server.HttpConnectionFactory;
import org.eclipse.jetty.server.NetworkConnectionLimit;
import org.eclipse.jetty.server.Request;
import org.eclipse.jetty.server.Response;
import org.eclipse.jetty.server.Server;
import org.eclipse.jetty.server.ServerConnector;
import org.eclipse.jetty.util.Callback;
import org.eclipse.jetty.util.thread.QueuedThreadPool;

public final class JettyServer {
    private record Exchange(Request request, Response response) implements Service.Call {
        public String method() { return request.getMethod(); }
        public String path() { return request.getHttpURI().getPath(); }
        public String query() { return request.getHttpURI().getQuery(); }
        public String peer() {
            return ((InetSocketAddress) request.getConnectionMetaData().getRemoteSocketAddress())
                    .getAddress().getHostAddress();
        }
        public List<String> authorization() { return request.getHeaders().getValuesList(HttpHeader.AUTHORIZATION); }
        public InputStream body() { return Content.Source.asInputStream(request); }
        public void reply(int status, String challenge, byte[] json) throws IOException {
            response.setStatus(status);
            if (challenge != null) response.getHeaders().put("WWW-Authenticate", challenge);
            if (json != null) response.getHeaders().put(HttpHeader.CONTENT_TYPE, "application/json");
            response.getHeaders().put(HttpHeader.CONTENT_LENGTH, json == null ? 0 : json.length);
            Content.Sink.write(response, true, json == null ? ByteBuffer.allocate(0) : ByteBuffer.wrap(json));
        }
        public OutputStream stream() {
            response.setStatus(200);
            response.getHeaders().put(HttpHeader.CONTENT_TYPE, "application/octet-stream");
            return Content.Sink.asOutputStream(response);
        }
    }

    public static void main(String[] args) throws Exception {
        String workload = System.getProperty("workload");
        var handler = Service.of(workload, args);
        var threads = new QueuedThreadPool(16);
        threads.setVirtualThreadsExecutor(Executors.newVirtualThreadPerTaskExecutor());
        var server = new Server(threads);
        var http = new HttpConfiguration();
        http.setSendServerVersion(false);
        var connections = new HttpConnectionFactory(http);
        if (workload.equals("w5")) {  // memory per open connection counts there
            connections.setInputBufferSize(1024);
            http.setOutputBufferSize(1024);
            http.setHeaderCacheSize(0);  // from the second request on, 100 KB for each connection by default
        }
        var connector = new ServerConnector(server, 1, 1, connections);
        connector.setHost("127.0.0.1");
        connector.setPort(Integer.parseInt(args[0]));
        connector.setAcceptQueueSize(Integer.parseInt(args[2]));
        connector.setIdleTimeout(Service.idle(workload).toMillis());
        server.addConnector(connector);
        server.addBean(new NetworkConnectionLimit(Integer.parseInt(args[1]), connector));
        server.setHandler(new Handler.Abstract() {
            @Override
            public boolean handle(Request request, Response response, Callback callback) throws Exception {
                handler.handle(new Exchange(request, response));
                callback.succeeded();
                return true;
            }
        });
        server.start();
        System.out.println("listening on http://127.0.0.1:" + connector.getLocalPort());
        server.join();
    }
}
