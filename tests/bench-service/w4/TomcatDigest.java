// W4: identical bounded ASCII parser and canonical big-endian SHA-256 input.
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HexFormat;

public final class TomcatDigest extends HttpServlet {
    private static final int MAX_BODY = 4096;
    private static final int MAX_RECORDS = 128;

    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        if (!Thread.currentThread().isVirtual()) {
            answer(resp, 500, "{\"error\":\"configuration\"}");
            return;
        }
        if (!req.getRequestURI().equals("/digest") || !req.getMethod().equals("POST")
                || (req.getQueryString() != null && !req.getQueryString().isEmpty())) {
            invalid(resp);
            return;
        }
        byte[] body = req.getInputStream().readNBytes(MAX_BODY + 1);
        if (body.length == 0 || body.length > MAX_BODY) {
            invalid(resp);
            return;
        }
        byte[] packed = new byte[4 * MAX_RECORDS];
        int value = 0;
        int digits = 0;
        int count = 0;
        for (byte octet : body) {
            if (octet == 10) {
                if (digits == 0 || count >= MAX_RECORDS) {
                    invalid(resp);
                    return;
                }
                int offset = 4 * count;
                packed[offset] = (byte) (value >>> 24);
                packed[offset + 1] = (byte) (value >>> 16);
                packed[offset + 2] = (byte) (value >>> 8);
                packed[offset + 3] = (byte) value;
                count++;
                digits = 0;
                value = 0;
            } else {
                if (octet < 48 || octet > 57 || digits >= 9 || (digits > 0 && value == 0)) {
                    invalid(resp);
                    return;
                }
                value = value * 10 + octet - 48;
                digits++;
            }
        }
        if (digits != 0 || count == 0) {
            invalid(resp);
            return;
        }
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            digest.update(packed, 0, count * 4);
            String hash = HexFormat.of().formatHex(digest.digest());
            answer(resp, 200, "{\"count\":" + count + ",\"sha256\":\"" + hash + "\"}");
        } catch (NoSuchAlgorithmException error) {
            answer(resp, 500, "{\"error\":\"configuration\"}");
        }
    }

    private static void invalid(HttpServletResponse resp) throws IOException {
        answer(resp, 400, "{\"error\":\"invalid\"}");
    }

    private static void answer(HttpServletResponse resp, int status, String text) throws IOException {
        byte[] body = text.getBytes(StandardCharsets.UTF_8);
        resp.setStatus(status);
        resp.setContentType("application/json");
        resp.setContentLength(body.length);
        resp.getOutputStream().write(body);
    }

    public static void main(String[] args) throws Exception {
        TomcatInfo.run(new TomcatDigest(), "/*", args);
    }
}
