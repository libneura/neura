// W10 composes the same implementations used by the narrow fixtures.
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.nio.file.Path;
import java.util.regex.Pattern;

public final class TomcatMixed extends HttpServlet {
    private static final Pattern INFO_QUERY = Pattern.compile("n=(0|[1-9][0-9]{0,8})");
    private final TomcatInfo info = new TomcatInfo();
    private final TomcatDigest digest = new TomcatDigest();
    private final TomcatStream stream = new TomcatStream();
    private final TomcatFanout fanout;
    private final TomcatPrivate privateApi;

    TomcatMixed(TomcatFanout fanout, TomcatPrivate privateApi) {
        this.fanout = fanout;
        this.privateApi = privateApi;
    }

    @Override
    protected void service(HttpServletRequest request, HttpServletResponse response) throws IOException {
        switch (request.getRequestURI()) {
            case "/info" -> {
                String query = request.getQueryString();
                if (!request.getMethod().equals("GET") || query == null || !INFO_QUERY.matcher(query).matches()) {
                    response.setStatus(400);
                    response.setContentType("application/json");
                    response.getWriter().write("{\"error\":\"invalid\"}");
                } else {
                    info.service(request, response);
                }
            }
            case "/digest" -> digest.service(request, response);
            case "/private" -> privateApi.service(request, response);
            case "/ok", "/fail", "/slow", "/mixed", "/corrupt" -> fanout.service(request, response);
            case "/stream", "/early", "/ping" -> stream.service(request, response);
            default -> {
                response.setStatus(404);
                response.setContentType("application/json");
                response.getWriter().write("{\"error\":\"missing\"}");
            }
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 8) throw new IllegalArgumentException("port maxConnections backlog instance keys port0 port1 port2");
        TomcatInfo.run(new TomcatMixed(TomcatFanout.fromPorts(args, 5), TomcatPrivate.fromKeys(Path.of(args[4]))),
                       "/*", args);
    }
}
