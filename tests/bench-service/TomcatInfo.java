// W1 production-stack reference. Deliberately bound to local benchmark traffic.
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.net.InetAddress;
import java.nio.file.Files;
import java.nio.file.Path;
import org.apache.catalina.startup.Tomcat;
import org.apache.coyote.http11.Http11NioProtocol;

public final class TomcatInfo extends HttpServlet {
    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        if (!Thread.currentThread().isVirtual()) {
            resp.setStatus(500);
            return;
        }
        if (!Info.valid(req.getMethod(), req.getRequestURI(), req.getQueryString())) {
            resp.setStatus(400);
            return;
        }
        byte[] result = Info.body(req.getMethod(), req.getQueryString(), req.getRemoteAddr());
        resp.setStatus(200);
        resp.setContentType("application/json");
        resp.setContentLength(result.length);
        resp.getOutputStream().write(result);
    }

    static void run(HttpServlet servlet, String path, String[] args) throws Exception {
        run(servlet, path, args, 5000, false);
    }

    static void run(HttpServlet servlet, String path, String[] args, int idleMs, boolean idle) throws Exception {
        int port = Integer.parseInt(args[0]);
        int maxConnections = Integer.parseInt(args[1]);
        int acceptCount = Integer.parseInt(args[2]);
        if (port < 0 || port > 65535 || maxConnections < 1 || acceptCount < 1)
            throw new IllegalArgumentException("expected port (0–65535), max connections (>0), listen backlog (>0)");
        Path instance = Path.of(args[3]).toAbsolutePath();
        Path empty = Files.createDirectory(instance.resolve("empty"));
        var server = new Tomcat();
        server.setBaseDir(instance.toString());
        server.setPort(port);
        var connector = server.getConnector();
        var protocol = (Http11NioProtocol) connector.getProtocolHandler();
        protocol.setAddress(InetAddress.getByName("127.0.0.1"));
        if (!connector.setProperty("useVirtualThreads", "true"))
            throw new IllegalStateException("Tomcat rejected virtual-thread configuration");
        protocol.setMaxConnections(maxConnections);
        protocol.setAcceptCount(acceptCount);
        protocol.setMaxKeepAliveRequests(-1);
        protocol.setConnectionTimeout(idleMs);
        protocol.setKeepAliveTimeout(idleMs);
        if (idle) {  // W5 measures memory per open connection, so not 8 KiB each way as by default
            for (var setting : new String[][] {{"socket.appReadBufSize", "1024"}, {"socket.appWriteBufSize", "1024"},
                    {"socket.bufferPool", "0"}})
                if (!protocol.setProperty(setting[0], setting[1])) throw new IllegalStateException(setting[0]);
        }

        var context = server.addContext("", empty.toString());
        Tomcat.addServlet(context, "benchmark", servlet);
        context.addServletMapping(path, "benchmark");
        Runtime.getRuntime().addShutdownHook(new Thread(() -> {
            try {
                server.stop();
                server.destroy();
            } catch (Exception error) {
                error.printStackTrace(System.err);
            }
        }));
        server.start();
        System.out.println("listening on http://127.0.0.1:" + connector.getLocalPort());
        server.getServer().await();
    }
    public static void main(String[] args) throws Exception {
        run(new TomcatInfo(), "/info", args);
    }
}
