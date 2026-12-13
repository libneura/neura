// W9 chunked HTTP/1.1 response over the same loopback-only Tomcat servlet.
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.regex.Pattern;

public final class TomcatStream extends HttpServlet {
    private static final Pattern COUNT = Pattern.compile("[1-9][0-9]{0,3}");

    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        String path = req.getRequestURI();
        String query = req.getQueryString();
        if (!Thread.currentThread().isVirtual()) {
            json(resp, 500, "{\"error\":\"configuration\"}");
            return;
        }
        if (!req.getMethod().equals("GET") || req.getInputStream().read() != -1) {
            json(resp, 400, "{\"error\":\"invalid\"}");
            return;
        }
        if (path.equals("/ping") && (query == null || query.isEmpty())) {
            json(resp, 200, "{\"ok\":true}");
            return;
        }
        boolean early = path.equals("/early");
        if ((!path.equals("/stream") && !early) || query == null || !COUNT.matcher(query).matches()
                || Integer.parseInt(query) > 2048) {
            json(resp, 400, "{\"error\":\"invalid\"}");
            return;
        }
        int count = Integer.parseInt(query);
        resp.setStatus(200);
        resp.setContentType("application/octet-stream");
        var output = resp.getOutputStream();
        byte[] bytes = new byte[4096];
        for (int index = 0; index < bytes.length; index++) bytes[index] = (byte) (index % 251);
        for (int index = 0; index < count; index++) {
            bytes[0] = (byte) (index >>> 24);
            bytes[1] = (byte) (index >>> 16);
            bytes[2] = (byte) (index >>> 8);
            bytes[3] = (byte) index;
            output.write(bytes);
            output.flush();
            if (early && index == 0 && count > 1) {
                try {
                    Thread.sleep(250);
                } catch (InterruptedException stopped) {
                    Thread.currentThread().interrupt();
                    throw new IOException("stream interrupted", stopped);
                }
            }
        }
    }

    private static void json(HttpServletResponse resp, int status, String text) throws IOException {
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        resp.setStatus(status);
        resp.setContentType("application/json");
        resp.setContentLength(bytes.length);
        resp.getOutputStream().write(bytes);
    }

    public static void main(String[] args) throws Exception {
        TomcatInfo.run(new TomcatStream(), "/*", args);
    }
}
