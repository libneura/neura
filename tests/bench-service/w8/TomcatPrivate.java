// W8 synthetic authentication/tenant authorization, on loopback only.
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.regex.Pattern;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

public final class TomcatPrivate extends HttpServlet {
    private static final Pattern KEY = Pattern.compile("0|[1-9][0-9]{0,7}");
    private static final Pattern HEADER = Pattern.compile("W8 (alpha|beta|auditor)\\.([0-9a-f]{64})");
    // One keyed Mac per principal, cloned per request: no provider lookup on the request path.
    private final Map<String, Mac> macs = new java.util.HashMap<>();

    TomcatPrivate(Map<String, byte[]> keys) {
        try {
            for (var entry : keys.entrySet()) {
                Mac mac = Mac.getInstance("HmacSHA256");
                mac.init(new SecretKeySpec(entry.getValue(), "HmacSHA256"));
                mac.clone(); // fail at start if the provider cannot
                macs.put(entry.getKey(), mac);
            }
        } catch (GeneralSecurityException | CloneNotSupportedException error) {
            throw new IllegalStateException(error);
        }
    }

    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        String query = req.getQueryString();
        if (!Thread.currentThread().isVirtual()) {
            answer(resp, 500, "{\"error\":\"configuration\"}");
            return;
        }
        if (!req.getRequestURI().equals("/private") || !req.getMethod().equals("GET")
                || query == null || !KEY.matcher(query).matches() || req.getInputStream().read() != -1) {
            answer(resp, 400, "{\"error\":\"invalid\"}");
            return;
        }
        var headers = req.getHeaders("Authorization");
        String authorization = headers.hasMoreElements() ? headers.nextElement() : "";
        var match = HEADER.matcher(authorization);
        if (headers.hasMoreElements() || authorization.length() > 76 || !match.matches()) {
            unauthorized(resp);
            return;
        }
        String principal = match.group(1);
        try {
            Mac mac = (Mac) macs.get(principal).clone();
            byte[] expected = mac.doFinal(("w8-v1\nGET\n/private\n" + query + "\n" + principal)
                    .getBytes(StandardCharsets.US_ASCII));
            if (!MessageDigest.isEqual(expected, HexFormat.of().parseHex(match.group(2)))) {
                unauthorized(resp);
                return;
            }
        } catch (CloneNotSupportedException error) {
            answer(resp, 500, "{\"error\":\"configuration\"}");
            return;
        }
        int id = Integer.parseInt(query);
        String tenant = id % 2 == 0 ? "alpha" : "beta";
        if (!principal.equals(tenant)) {
            answer(resp, 403, "{\"error\":\"forbidden\"}");
            return;
        }
        answer(resp, 200, "{\"id\":" + id + ",\"tenant\":\"" + tenant
                + "\",\"restricted\":" + (1 + id % 997) + "}");
    }

    private static void unauthorized(HttpServletResponse resp) throws IOException {
        resp.setHeader("WWW-Authenticate", "W8 realm=\"synthetic\"");
        answer(resp, 401, "{\"error\":\"unauthenticated\"}");
    }

    private static void answer(HttpServletResponse resp, int status, String text) throws IOException {
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        resp.setStatus(status);
        resp.setContentType("application/json");
        resp.setContentLength(bytes.length);
        resp.getOutputStream().write(bytes);
    }

    static TomcatPrivate fromKeys(Path keyFile) throws IOException {
        var properties = new Properties();
        try (var input = Files.newInputStream(keyFile)) {
            properties.load(input);
        }
        var keys = new java.util.HashMap<String, byte[]>();
        for (String user : List.of("alpha", "beta", "auditor")) {
            String raw = properties.getProperty("w8." + user, "");
            if (!raw.matches("[0-9a-f]{64}")) {
                throw new IllegalArgumentException("three distinct synthetic keys required");
            }
            byte[] key = HexFormat.of().parseHex(raw);
            if (keys.values().stream().anyMatch(previous -> Arrays.equals(key, previous))) {
                throw new IllegalArgumentException("three distinct synthetic keys required");
            }
            keys.put(user, key);
        }
        return new TomcatPrivate(keys);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 5) throw new IllegalArgumentException("port maxConnections backlog instance syntheticKeysFile");
        TomcatInfo.run(fromKeys(Path.of(args[4])), "/*", args);
    }
}
