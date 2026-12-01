#ifndef _CROSSDESK_RTC_CONFIG_H_
#define _CROSSDESK_RTC_CONFIG_H_

// Pre-configured self-hosted services. The client ships ready to use: no
// account login and no manual server configuration is required.
#define CROSSDESK_RTC_TOKEN_HOST "47.87.64.220"
#define CROSSDESK_RTC_TOKEN_PORT 8710
#define CROSSDESK_RTC_TOKEN_PATH "/rtc-token"

#define CROSSDESK_DEFAULT_SIGNAL_HOST "47.87.64.220"
#define CROSSDESK_DEFAULT_SIGNAL_PORT 9099

// Video: publish the highest stream the RTC SDK accepts for screen content.
// Up to 4K (3840x2160) at 60 fps. The captured resolution is kept as-is and
// only scaled down when it exceeds the 4K ceiling.
#define CROSSDESK_RTC_MAX_FPS 60
#define CROSSDESK_RTC_MAX_WIDTH 3840
#define CROSSDESK_RTC_MAX_HEIGHT 2160

// Screen-content bitrate ladder, in kbps. The first value that the SDK accepts
// for the negotiated stream is used; if every value is rejected the SDK
// auto-calculated bitrate (-1) is used instead.
#define CROSSDESK_RTC_BITRATE_4K_KBPS 40000
#define CROSSDESK_RTC_BITRATE_1440P_KBPS 30000
#define CROSSDESK_RTC_BITRATE_1080P_KBPS 20000
#define CROSSDESK_RTC_BITRATE_720P_KBPS 12000
#define CROSSDESK_RTC_BITRATE_SD_KBPS 6000

#define CROSSDESK_RTC_KEYFRAME_INTERVAL_MS 1000

#endif
