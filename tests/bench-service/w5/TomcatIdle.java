// W5 matches Neura's fixed plain HTTP/1.1 10-second head/keep-alive limit.
public final class TomcatIdle {
    public static void main(String[] args) throws Exception {
        TomcatInfo.run(new TomcatInfo(), "/info", args, 10000);
    }
}
