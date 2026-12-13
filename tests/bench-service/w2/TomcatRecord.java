// W2 uses the same bounded loopback Tomcat transport as W1.
import com.zaxxer.hikari.HikariConfig;
import com.zaxxer.hikari.HikariDataSource;
import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.sql.SQLException;
import java.util.concurrent.Semaphore;
import java.util.regex.Pattern;

public final class TomcatRecord extends HttpServlet {
    static final Pattern KEY = Pattern.compile("0|[1-9][0-9]{0,4}");
    static final String QUERY = "SELECT points, balance FROM bench_w2.records WHERE id = ?::int4";
    private final HikariDataSource pool;
    // Bound total executing and waiting DB requests, separately from TCP limits.
    private final Semaphore admission = new Semaphore(8 + 64);

    TomcatRecord(HikariDataSource pool) {
        this.pool = pool;
    }

    @Override
    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        if (!Thread.currentThread().isVirtual()) {
            resp.setStatus(500);
            return;
        }
        String key = req.getQueryString();
        if (!req.getMethod().equals("GET") || !req.getRequestURI().equals("/record") ||
                key == null || !KEY.matcher(key).matches() || Integer.parseInt(key) > 65535) {
            resp.setStatus(400);
            return;
        }
        int id = Integer.parseInt(key);
        if (!admission.tryAcquire()) {
            resp.setStatus(503);
            return;
        }
        long points;
        long balance;
        try (var connection = pool.getConnection();
             var statement = connection.prepareStatement(QUERY)) {
            statement.setLong(1, id);
            try (var rows = statement.executeQuery()) {
                if (!rows.next()) throw new SQLException("missing benchmark row");
                points = rows.getLong("points");
                if (rows.wasNull()) throw new SQLException("missing points");
                balance = rows.getLong("balance");
                if (rows.wasNull() || rows.next()) throw new SQLException("unexpected benchmark result");
            }
        } catch (SQLException error) {
            resp.setStatus(500);
            return;
        } finally {
            admission.release();
        }
        byte[] result = ("{\"id\":" + id + ",\"points\":" + points + ",\"balance\":" + balance + "}")
                .getBytes(StandardCharsets.UTF_8);
        resp.setStatus(200);
        resp.setContentType("application/json");
        resp.setContentLength(result.length);
        resp.getOutputStream().write(result);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 5) throw new IllegalArgumentException("port maxConnections backlog instance dbPort");
        int dbPort = Integer.parseInt(args[4]);
        if (dbPort < 1 || dbPort > 65535) throw new IllegalArgumentException("invalid PostgreSQL port");
        String password = System.getenv("NEURA_W2_PASSWORD");
        if (password == null || password.isEmpty()) throw new IllegalArgumentException("NEURA_W2_PASSWORD required");
        var settings = new HikariConfig();
        settings.setJdbcUrl("jdbc:postgresql://127.0.0.1:" + dbPort
                + "/w2?sslmode=disable&prepareThreshold=0&connectTimeout=1&socketTimeout=2");
        settings.setUsername("w2_reader");
        settings.setPassword(password);
        settings.setReadOnly(true);
        settings.setMaximumPoolSize(8);
        settings.setMinimumIdle(8);
        settings.setConnectionTimeout(1000);
        settings.setValidationTimeout(1000);
        try (var pool = new HikariDataSource(settings)) {
            TomcatInfo.run(new TomcatRecord(pool), "/record", args);
        }
    }
}
