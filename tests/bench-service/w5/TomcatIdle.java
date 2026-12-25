// W5 matches Neura's fixed plain HTTP/1.1 10-second head/keep-alive limit,
// with small buffers for each connection.
public final class TomcatIdle {
    public static void main(String[] args) throws Exception {
        TomcatInfo.run(new TomcatInfo(), "/info", args, 10000, protocol -> {
            // W5 measures memory per open connection, so not 8 KiB each way as by default.
            for (var setting : new String[][] {{"socket.appReadBufSize", "1024"}, {"socket.appWriteBufSize", "1024"},
                    {"socket.bufferPool", "0"}})
                if (!protocol.setProperty(setting[0], setting[1])) throw new IllegalStateException(setting[0]);
        });
    }
}
