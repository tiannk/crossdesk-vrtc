package cn.crossdesk.mobile;

/**
 * Services this build is preconfigured against, so a freshly installed app can
 * connect without any account or first-run setup. Overridable from the
 * connection screen, which keeps the fields editable for self-hosted servers.
 */
final class MobileServices {
    /** Desktop control server (MiniRTC signaling, ids, input, files). */
    static final String SIGNAL_HOST = "47.87.64.220";
    static final int SIGNAL_PORT = 9099;
    /** Volcengine RTC token endpoint; returns app id and a short-lived token. */
    static final String RTC_TOKEN_URL = "http://47.87.64.220:8710/rtc-token";

    private MobileServices() { }
}
