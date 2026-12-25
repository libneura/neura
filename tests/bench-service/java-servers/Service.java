// The W1-W10 services without a web framework: the checks, algorithms, statements and deadlines
// of the Tomcat servlets in the directories beside this one. HelidonServer and JettyServer adapt it.
import com.zaxxer.hikari.HikariConfig;
import com.zaxxer.hikari.HikariDataSource;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.Proxy;
import java.net.URI;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.sql.Connection;
import java.sql.SQLException;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.Set;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;
import java.util.regex.Pattern;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

// Each workload has a class of its own, W1 to W10: a row of results depends only on its own
// (score.py, java_part).
final class Service {
    /** What a handler needs of a request and its response. */
    interface Call {
        String method();
        String path();
        String query();  // raw; null or "" without one
        String peer();
        List<String> authorization();
        InputStream body() throws IOException;
        void reply(int status, String challenge, byte[] json) throws IOException;  // json null: no body
        OutputStream stream() throws IOException;  // 200, application/octet-stream, chunked
    }

    interface Handler { void handle(Call call) throws IOException; }

    private static final String INVALID = "{\"error\":\"invalid\"}";
    private static final String CONFIGURATION = "{\"error\":\"configuration\"}";

    /** Arguments as the Tomcat services take them: port maxConnections backlog instance [...]. */
    static Handler of(String workload, String[] args) throws Exception {
        Handler handler = switch (workload) {
            case "w1", "w5" -> W1::info;
            case "w2" -> W2.record(pool("w2", "w2_reader", "NEURA_W2_PASSWORD", args[4], true));
            case "w3" -> W3.fanout(args, 4);
            case "w4" -> W4::digest;
            case "w7" -> W7.write(pool("w7", "w7_writer", "NEURA_W7_PASSWORD", args[4], false));
            case "w8" -> W8.access(Path.of(args[4]));
            case "w9" -> W9::stream;
            case "w10" -> W10.mixed(args);
            default -> throw new IllegalArgumentException("unknown workload " + workload);
        };
        return call -> {
            if (Thread.currentThread().isVirtual()) handler.handle(call);
            else json(call, 500, CONFIGURATION);
        };
    }

    /** How long a connection may be idle: as TomcatInfo and, for W5, TomcatIdle set it. */
    static Duration idle(String workload) {
        return Duration.ofSeconds(workload.equals("w5") ? 10 : 5);
    }

    private static void json(Call call, int status, String text) throws IOException {
        call.reply(status, null, text.getBytes(StandardCharsets.UTF_8));
    }

    private static HikariDataSource pool(String database, String user, String variable, String port, boolean readOnly) {
        String password = System.getenv(variable);
        if (password == null || password.isEmpty()) throw new IllegalArgumentException(variable + " required");
        var settings = new HikariConfig();
        settings.setJdbcUrl("jdbc:postgresql://127.0.0.1:" + Integer.parseInt(port) + "/" + database
                + "?sslmode=disable&connectTimeout=1&socketTimeout=2");
        settings.setUsername(user);
        settings.setPassword(password);
        settings.setReadOnly(readOnly);
        settings.setMaximumPoolSize(8);
        settings.setMinimumIdle(8);
        settings.setConnectionTimeout(1000);
        settings.setValidationTimeout(1000);
        return new HikariDataSource(settings);
    }

    static final class W1 {
        private static void info(Call call) throws IOException {
            if (Info.valid(call.method(), call.path(), call.query()))
                call.reply(200, null, Info.body(call.method(), call.query(), call.peer()));
            else call.reply(400, null, null);
        }
    }

    static final class W2 {
        private static final Pattern RECORD = Pattern.compile("0|[1-9][0-9]{0,4}");

        private static Handler record(HikariDataSource pool) {
            var admission = new Semaphore(8 + 64);
            return call -> {
                String key = call.query();
                if (!call.method().equals("GET") || !call.path().equals("/record") || key == null
                        || !RECORD.matcher(key).matches() || Integer.parseInt(key) > 65535) {
                    call.reply(400, null, null);
                    return;
                }
                int id = Integer.parseInt(key);
                if (!admission.tryAcquire()) {
                    call.reply(503, null, null);
                    return;
                }
                long points;
                long balance;
                try (var connection = pool.getConnection();
                     var statement = connection.prepareStatement(TomcatRecord.QUERY)) {
                    statement.setLong(1, id);
                    try (var rows = statement.executeQuery()) {
                        if (!rows.next()) throw new SQLException("missing benchmark row");
                        points = rows.getLong("points");
                        if (rows.wasNull()) throw new SQLException("missing points");
                        balance = rows.getLong("balance");
                        if (rows.wasNull() || rows.next()) throw new SQLException("unexpected benchmark result");
                    }
                } catch (SQLException error) {
                    call.reply(500, null, null);
                    return;
                } finally {
                    admission.release();
                }
                json(call, 200, "{\"id\":" + id + ",\"points\":" + points + ",\"balance\":" + balance + "}");
            };
        }
    }

    static final class W3 {
        private static final long LIMIT_NS = TimeUnit.MILLISECONDS.toNanos(80);
        private static final Pattern FANOUT = Pattern.compile("0|[1-9][0-9]{0,5}");
        private static final Set<String> MODES = Set.of("/ok", "/fail", "/slow", "/mixed", "/corrupt");

        private static String downstream(int port, String mode, int key, int branch, long deadline) {
            long left = deadline - System.nanoTime();
            if (left <= 0) return "";
            int millis = (int) Math.max(1, left / 1_000_000);
            try {
                var connection = (HttpURLConnection) URI.create("http://127.0.0.1:" + port + mode + "?" + key)
                        .toURL().openConnection(Proxy.NO_PROXY);
                connection.setConnectTimeout(millis);
                connection.setReadTimeout(millis);
                connection.setInstanceFollowRedirects(false);
                if (connection.getResponseCode() != 200) return "";
                try (var body = connection.getInputStream()) {
                    String value = new String(body.readAllBytes(), StandardCharsets.UTF_8);
                    return value.equals(Integer.toString(key * 3 + branch)) ? value : "";
                }
            } catch (IOException failure) {
                return "";
            }
        }

        private static Handler fanout(String[] args, int offset) {
            int[] ports = new int[3];
            for (int i = 0; i < 3; i++) ports[i] = Integer.parseInt(args[offset + i]);
            return call -> {
                String mode = call.path();
                String raw = call.query();
                if (!call.method().equals("GET") || !MODES.contains(mode) || raw == null || !FANOUT.matcher(raw).matches()) {
                    json(call, 400, INVALID);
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
                            pending.add(tasks.submit(() -> downstream(ports[index], mode, key, index, deadline)));
                        }
                        for (int branch = 0; branch < 3; branch++) {
                            long left = deadline - System.nanoTime();
                            if (left <= 0) throw new TimeoutException();
                            values[branch] = pending.get(branch).get(left, TimeUnit.NANOSECONDS);
                        }
                    } catch (TimeoutException timeout) {
                        expired = true;
                    } catch (ExecutionException | InterruptedException failure) {
                        if (failure instanceof InterruptedException) Thread.currentThread().interrupt();
                        json(call, 500, CONFIGURATION);
                        return;
                    } finally {
                        for (var item : pending) if (!item.isDone()) item.cancel(true);
                    }
                }
                if (expired || System.nanoTime() - deadline >= 0) json(call, 504, "{\"error\":\"deadline\"}");
                else if (values[0].isEmpty() || values[1].isEmpty() || values[2].isEmpty())
                    json(call, 502, "{\"error\":\"downstream\"}");
                else json(call, 200, "{\"key\":" + key + ",\"values\":[" + String.join(",", values) + "]}");
            };
        }
    }

    static final class W4 {
        private static void digest(Call call) throws IOException {
            String query = call.query();
            if (!call.path().equals("/digest") || !call.method().equals("POST") || (query != null && !query.isEmpty())) {
                json(call, 400, INVALID);
                return;
            }
            byte[] body = call.body().readNBytes(4097);
            if (body.length == 0 || body.length > 4096) {
                json(call, 400, INVALID);
                return;
            }
            byte[] packed = new byte[4 * 128];
            int value = 0;
            int digits = 0;
            int count = 0;
            for (byte octet : body) {
                if (octet == 10) {
                    if (digits == 0 || count >= 128) {
                        json(call, 400, INVALID);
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
                        json(call, 400, INVALID);
                        return;
                    }
                    value = value * 10 + octet - 48;
                    digits++;
                }
            }
            if (digits != 0 || count == 0) {
                json(call, 400, INVALID);
                return;
            }
            try {
                MessageDigest digest = MessageDigest.getInstance("SHA-256");
                digest.update(packed, 0, count * 4);
                json(call, 200, "{\"count\":" + count + ",\"sha256\":\"" + HexFormat.of().formatHex(digest.digest()) + "\"}");
            } catch (GeneralSecurityException error) {
                json(call, 500, CONFIGURATION);
            }
        }
    }

    static final class W7 {
        private static final Pattern WRITE = Pattern.compile("0|[1-9][0-9]{0,7}");
        private static final Set<String> WRITES = Set.of("/write", "/rollback", "/fault");

        private static void put(Connection connection, String table, int id, int units) throws SQLException {
            try (var command = connection.prepareStatement(
                    "INSERT INTO bench_w7." + table + " (id, units) VALUES (?::int4, ?::int4)")) {
                command.setLong(1, id);
                command.setLong(2, units);
                if (command.executeUpdate() != 1) throw new SQLException("expected one inserted row");
            }
        }

        private static void failure(Call call, int status, String kind) throws IOException {
            json(call, status, "{\"error\":\"" + kind + "\"}");
        }

        /** The error to answer, or null after the commit. */
        private static String transact(HikariDataSource pool, String path, int id, int units) {
            try (var connection = pool.getConnection()) {
                connection.setAutoCommit(false);
                try {
                    try (var configure = connection.createStatement()) {
                        configure.execute("SET TRANSACTION ISOLATION LEVEL READ COMMITTED; "
                                + "SET LOCAL synchronous_commit = on");  // one round trip
                    }
                    try {
                        put(connection, "receipts", id, units);
                    } catch (SQLException fault) {
                        if (!"23505".equals(fault.getSQLState())) throw fault;
                        connection.rollback();
                        return "conflict";
                    }
                    if (path.equals("/rollback")) {
                        connection.rollback();
                        return "rollback";
                    }
                    try {
                        put(connection, "audit", id, path.equals("/fault") ? -units : units);
                    } catch (SQLException fault) {
                        if (!path.equals("/fault") || !"23514".equals(fault.getSQLState())) throw fault;
                        connection.rollback();
                        return "rollback";
                    }
                    if (path.equals("/fault")) {
                        connection.rollback();
                        return "database";
                    }
                    connection.commit();
                    return null;
                } catch (SQLException failure) {
                    connection.rollback();
                    return "database";
                }
            } catch (SQLException failure) {
                return "database";
            }
        }

        private static Handler write(HikariDataSource pool) {
            var admission = new Semaphore(8 + 64);
            return call -> {
                String query = call.query();
                String path = call.path();
                if (!call.method().equals("POST") || !WRITES.contains(path) || query == null
                        || !WRITE.matcher(query).matches() || call.body().read() != -1) {
                    json(call, 400, INVALID);
                    return;
                }
                int id = Integer.parseInt(query);
                int units = 1 + id % 997;
                if (!admission.tryAcquire()) {
                    failure(call, 503, "pool");
                    return;
                }
                String error;
                try {
                    error = transact(pool, path, id, units);
                } finally {
                    admission.release();
                }
                if (error == null) json(call, 201, "{\"id\":" + id + ",\"units\":" + units + ",\"committed\":true}");
                else failure(call, error.equals("database") ? 500 : 409, error);
            };
        }
    }

    static final class W8 {
        private static final Pattern NUMBER = Pattern.compile("0|[1-9][0-9]{0,7}");
        private static final Pattern HEADER = Pattern.compile("W8 (alpha|beta|auditor)\\.([0-9a-f]{64})");

        private static Handler access(Path keyFile) throws Exception {
            var properties = new Properties();
            try (var input = Files.newInputStream(keyFile)) {
                properties.load(input);
            }
            Map<String, Mac> macs = new HashMap<>();
            var keys = new ArrayList<byte[]>();
            for (String user : List.of("alpha", "beta", "auditor")) {
                String raw = properties.getProperty("w8." + user, "");
                if (!raw.matches("[0-9a-f]{64}")) throw new IllegalArgumentException("three distinct synthetic keys required");
                byte[] key = HexFormat.of().parseHex(raw);
                if (keys.stream().anyMatch(previous -> Arrays.equals(key, previous)))
                    throw new IllegalArgumentException("three distinct synthetic keys required");
                keys.add(key);
                Mac mac = Mac.getInstance("HmacSHA256");
                mac.init(new SecretKeySpec(key, "HmacSHA256"));
                macs.put(user, mac);
            }
            return call -> {
                String query = call.query();
                if (!call.path().equals("/private") || !call.method().equals("GET") || query == null
                        || !NUMBER.matcher(query).matches() || call.body().read() != -1) {
                    json(call, 400, INVALID);
                    return;
                }
                List<String> headers = call.authorization();
                String authorization = headers.isEmpty() ? "" : headers.getFirst();
                var match = HEADER.matcher(authorization);
                if (headers.size() > 1 || authorization.length() > 76 || !match.matches()) {
                    unauthorized(call);
                    return;
                }
                String principal = match.group(1);
                try {
                    Mac mac = (Mac) macs.get(principal).clone();
                    byte[] expected = mac.doFinal(("w8-v1\nGET\n/private\n" + query + "\n" + principal)
                            .getBytes(StandardCharsets.US_ASCII));
                    if (!MessageDigest.isEqual(expected, HexFormat.of().parseHex(match.group(2)))) {
                        unauthorized(call);
                        return;
                    }
                } catch (CloneNotSupportedException error) {
                    json(call, 500, CONFIGURATION);
                    return;
                }
                int id = Integer.parseInt(query);
                String tenant = id % 2 == 0 ? "alpha" : "beta";
                if (principal.equals(tenant)) json(call, 200, "{\"id\":" + id + ",\"tenant\":\"" + tenant
                        + "\",\"restricted\":" + (1 + id % 997) + "}");
                else json(call, 403, "{\"error\":\"forbidden\"}");
            };
        }

        private static void unauthorized(Call call) throws IOException {
            call.reply(401, "W8 realm=\"synthetic\"", "{\"error\":\"unauthenticated\"}".getBytes(StandardCharsets.UTF_8));
        }
    }

    static final class W9 {
        private static final Pattern COUNT = Pattern.compile("[1-9][0-9]{0,3}");

        private static void stream(Call call) throws IOException {
            String path = call.path();
            String query = call.query();
            if (!call.method().equals("GET") || call.body().read() != -1) {
                json(call, 400, INVALID);
                return;
            }
            if (path.equals("/ping") && (query == null || query.isEmpty())) {
                json(call, 200, "{\"ok\":true}");
                return;
            }
            boolean early = path.equals("/early");
            if ((!path.equals("/stream") && !early) || query == null || !COUNT.matcher(query).matches()
                    || Integer.parseInt(query) > 2048) {
                json(call, 400, INVALID);
                return;
            }
            int count = Integer.parseInt(query);
            byte[] bytes = new byte[4096];
            for (int index = 0; index < bytes.length; index++) bytes[index] = (byte) (index % 251);
            try (var output = call.stream()) {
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
        }
    }

    static final class W10 {
        private static final Pattern LIGHT = Pattern.compile("n=(0|[1-9][0-9]{0,8})");

        private static Handler mixed(String[] args) throws Exception {
            Handler fanout = W3.fanout(args, 5);
            Handler access = W8.access(Path.of(args[4]));
            return call -> {
                switch (call.path()) {
                    case "/info" -> {
                        String query = call.query();
                        if (call.method().equals("GET") && query != null && LIGHT.matcher(query).matches()) W1.info(call);
                        else json(call, 400, INVALID);
                    }
                    case "/digest" -> W4.digest(call);
                    case "/private" -> access.handle(call);
                    case "/ok", "/fail", "/slow", "/mixed", "/corrupt" -> fanout.handle(call);
                    case "/stream", "/early", "/ping" -> W9.stream(call);
                    default -> json(call, 404, "{\"error\":\"missing\"}");
                }
            };
        }
    }
}
