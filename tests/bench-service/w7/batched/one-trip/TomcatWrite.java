// W7 with batched statements, for comparison only: from BEGIN to COMMIT, or to ROLLBACK, in one string: one round trip.
// Not the endpoint of the plan; see ../README.md.
import com.zaxxer.hikari.HikariConfig;
import com.zaxxer.hikari.HikariDataSource;
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.sql.Connection;
import java.sql.SQLException;
import java.util.Set;
import java.util.concurrent.Semaphore;
import java.util.regex.Pattern;

public final class TomcatWrite extends HttpServlet {
    private static final Pattern KEY = Pattern.compile("0|[1-9][0-9]{0,7}");
    private static final Set<String> PATHS = Set.of("/write", "/rollback", "/fault");
    private static final String RECEIPT = "INSERT INTO bench_w7.receipts (id, units) VALUES (?::int4, ?::int4)";
    private static final String AUDIT = "INSERT INTO bench_w7.audit (id, units) VALUES (?::int4, ?::int4)";
    private final HikariDataSource pool;
    private final Semaphore admission = new Semaphore(8 + 64);

    private record Reply(int status, String body) {}
    private static Reply error(int status, String kind) {
        return new Reply(status, "{\"error\":\"" + kind + "\"}");
    }

    TomcatWrite(HikariDataSource pool) {
        this.pool = pool;
    }

    private static void put(Connection connection, String statement, int id, int units) throws SQLException {
        try (var command = connection.prepareStatement(statement)) {
            command.setLong(1, id);
            command.setLong(2, units);
            if (command.executeUpdate() != 1) throw new SQLException("expected one inserted row");
        }
    }

    private static final String BEGIN = "BEGIN; SET TRANSACTION ISOLATION LEVEL READ COMMITTED; "
            + "SET LOCAL synchronous_commit = on; " + RECEIPT;
    private static final String ALL = BEGIN + "; " + AUDIT + "; COMMIT";
    private static final String UNDONE = BEGIN + "; ROLLBACK";

    private Reply transact(String path, int id) {
        if (!admission.tryAcquire()) return error(503, "pool");
        try (var connection = pool.getConnection()) {
            connection.setAutoCommit(true);
            int units = 1 + id % 997;
            boolean undone = path.equals("/rollback");
            int at = 0;
            try (var command = connection.prepareStatement(undone ? UNDONE : ALL)) {
                command.setLong(1, id);
                command.setLong(2, units);
                if (!undone) {
                    command.setLong(3, id);
                    command.setLong(4, path.equals("/fault") ? -units : units);
                }
                command.execute();
                for (; at < 3; at++) command.getMoreResults();
                if (command.getUpdateCount() != 1) throw new SQLException("expected one inserted row");
                if (undone) return error(409, "rollback");
                command.getMoreResults();
                if (command.getUpdateCount() != 1) throw new SQLException("expected one inserted row");
                return new Reply(201, "{\"id\":" + id + ",\"units\":" + units + ",\"committed\":true}");
            } catch (SQLException fault) {
                try (var undo = connection.createStatement()) {
                    undo.execute("ROLLBACK");
                }
                if ("23505".equals(fault.getSQLState())) return error(409, "conflict");
                if ("23514".equals(fault.getSQLState())) return error(409, "rollback");
                return error(500, "database");
            }
        } catch (SQLException failure) {
            return error(500, "database");
        } finally {
            admission.release();
        }
    }

    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        String query = req.getQueryString();
        String path = req.getRequestURI();
        Reply reply;
        if (!Thread.currentThread().isVirtual()) {
            reply = error(500, "configuration");
        } else if (!req.getMethod().equals("POST") || !PATHS.contains(path) || query == null
                || !KEY.matcher(query).matches() || req.getInputStream().read() != -1) {
            reply = error(400, "invalid");
        } else {
            reply = transact(path, Integer.parseInt(query));
        }
        byte[] result = reply.body().getBytes(StandardCharsets.UTF_8);
        resp.setStatus(reply.status());
        resp.setContentType("application/json");
        resp.setContentLength(result.length);
        resp.getOutputStream().write(result);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 5) throw new IllegalArgumentException("port maxConnections backlog instance dbPort");
        int dbPort = Integer.parseInt(args[4]);
        if (dbPort < 1 || dbPort > 65535) throw new IllegalArgumentException("invalid PostgreSQL port");
        String password = System.getenv("NEURA_W7_PASSWORD");
        if (password == null || password.isEmpty()) throw new IllegalArgumentException("NEURA_W7_PASSWORD required");
        var settings = new HikariConfig();
        settings.setJdbcUrl("jdbc:postgresql://127.0.0.1:" + dbPort
                + "/w7?sslmode=disable&connectTimeout=1&socketTimeout=2");
        settings.setUsername("w7_writer");
        settings.setPassword(password);
        settings.setReadOnly(false);
        settings.setMaximumPoolSize(8);
        settings.setMinimumIdle(8);
        settings.setConnectionTimeout(1000);
        settings.setValidationTimeout(1000);
        try (var pool = new HikariDataSource(settings)) {
            TomcatInfo.run(new TomcatWrite(pool), "/*", args);
        }
    }
}
