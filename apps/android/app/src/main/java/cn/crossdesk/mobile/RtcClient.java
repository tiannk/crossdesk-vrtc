package cn.crossdesk.mobile;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Surface;

import com.ss.bytertc.engine.RTCEngine;
import com.ss.bytertc.engine.RTCRoom;
import com.ss.bytertc.engine.RTCRoomConfig;
import com.ss.bytertc.engine.RTCRoomEx;
import com.ss.bytertc.engine.UserInfo;
import com.ss.bytertc.engine.VideoCanvas;
import com.ss.bytertc.engine.data.AudioRoute;
import com.ss.bytertc.engine.data.EngineConfig;
import com.ss.bytertc.engine.data.StreamIndex;
import com.ss.bytertc.engine.data.StreamInfo;
import com.ss.bytertc.engine.data.VideoFrameInfo;
import com.ss.bytertc.engine.handler.IRTCEngineEventHandler;
import com.ss.bytertc.engine.handler.IRTCRoomEventHandler;
import com.ss.bytertc.engine.type.ChannelProfile;
import com.ss.bytertc.engine.type.LiveMode;
import com.ss.bytertc.engine.type.MediaStreamType;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Screen picture and desktop audio for a remote session travel through
 * Volcengine RTC instead of the MiniRTC peer: the desktop publishes one video
 * stream per display into a room named after its device id, this client
 * subscribes to the display it is showing, and the SDK renders straight into
 * the picture surface.
 *
 * Signaling, input, clipboard and file transfer still use the MiniRTC peer.
 */
final class RtcClient {
    interface Callbacks {
        /** Encoded frame size of the stream being shown, before rotation. */
        void videoSize(int width, int height);
        /** Room joined and the host stream requested; wait for the first frame. */
        void joined();
        /** Media path unavailable; the session keeps running without picture. */
        void failed(String reason);
    }

    private static final String TAG = "CrossDeskRTC";
    /** Hosts publish a room per device with this prefix. */
    private static final String ROOM_PREFIX = "cd-";
    /** Hosts always publish under this uid inside their own room. */
    private static final String HOST_UID_PREFIX = "host-";

    private static final ExecutorService TOKEN = Executors.newSingleThreadExecutor(r -> {
        Thread thread = new Thread(r, "CrossDesk RTC token");
        thread.setDaemon(true);
        return thread;
    });

    private final Handler main = new Handler(Looper.getMainLooper());
    private final Context context;
    private final Callbacks callbacks;
    private final String deviceId, hostUid, roomId, viewerUid;

    private RTCEngine engine;
    private RTCRoom room;
    private Surface surface;
    private boolean started, stopped, joined, muted;
    private int display;
    private String videoStream, audioStream;

    private final IRTCEngineEventHandler engineEvents = new IRTCEngineEventHandler() {
        @Override public void onRemoteVideoSizeChanged(String streamId, StreamInfo info,
                                                       VideoFrameInfo frame) {
            if (frame == null || frame.width <= 0 || frame.height <= 0) return;
            final int width = frame.width, height = frame.height;
            main.post(() -> {
                if (stopped || videoStream == null || !videoStream.equals(streamId)) return;
                callbacks.videoSize(width, height);
            });
        }

        @Override public void onError(int error) {
            Log.w(TAG, "engine error " + error);
        }
    };

    private final IRTCRoomEventHandler roomEvents = new IRTCRoomEventHandler() {
        @Override public void onUserPublishStreamVideo(String streamId, StreamInfo info,
                                                       boolean published) {
            if (info == null) return;
            final String user = info.userId;
            final int index = info.streamIndex;
            main.post(() -> {
                if (stopped || !published || user == null || !user.equals(hostUid)) return;
                // Every display stays subscribed so switching is instant; only
                // the selected one is attached to the picture surface.
                subscribe(StreamIndex.fromId(index), MediaStreamType.RTC_MEDIA_STREAM_TYPE_VIDEO);
                if (index == display) attachVideo(streamId);
            });
        }

        @Override public void onUserPublishStreamAudio(String streamId, StreamInfo info,
                                                       boolean published) {
            if (info == null) return;
            final String user = info.userId;
            main.post(() -> {
                if (stopped || !published || user == null || !user.equals(hostUid)) return;
                subscribe(StreamIndex.STREAM_INDEX_MAIN,
                          MediaStreamType.RTC_MEDIA_STREAM_TYPE_AUDIO);
                audioStream = streamId;
                applyVolume();
            });
        }

        @Override public void onRoomStateChanged(String room, String uid, int state,
                                                 String extra) {
            Log.i(TAG, "room state " + state + " " + extra);
        }
    };

    RtcClient(Context context, String deviceId, Callbacks callbacks) {
        this.context = context.getApplicationContext();
        this.deviceId = deviceId;
        this.callbacks = callbacks;
        // A LAN session is addressed by address:port and carries no device id,
        // so it has no room to join.
        String id = deviceId.startsWith(ROOM_PREFIX)
                ? deviceId.substring(ROOM_PREFIX.length()) : deviceId;
        this.roomId = id.isEmpty() ? "" : ROOM_PREFIX + id;
        this.hostUid = HOST_UID_PREFIX + id;
        this.viewerUid = "viewer-android-" + Long.toHexString(System.nanoTime() & 0xffffffffL);
    }

    /** A LAN address cannot be resolved to a room, so media stays on MiniRTC. */
    boolean applicable() {
        return !roomId.isEmpty() && !deviceId.contains(":");
    }

    void start(Surface value) {
        surface = value;
        if (started || stopped) {
            applyCanvas();
            return;
        }
        if (!applicable()) return;
        started = true;
        TOKEN.execute(() -> {
            final JSONObject token = fetchToken();
            main.post(() -> {
                if (stopped) return;
                if (token == null) {
                    callbacks.failed("RTC token unavailable");
                    return;
                }
                join(token);
            });
        });
    }

    void setSurface(Surface value) {
        surface = value;
        main.post(this::applyCanvas);
    }

    /** Switches the visible display; subscriptions stay warm for instant return. */
    void selectDisplay(int index) {
        if (index == display) return;
        display = index;
        videoStream = null;
        main.post(() -> {
            if (stopped || room == null) return;
            subscribe(StreamIndex.fromId(index), MediaStreamType.RTC_MEDIA_STREAM_TYPE_VIDEO);
        });
    }

    void setMuted(boolean value) {
        muted = value;
        main.post(this::applyVolume);
    }

    void stop() {
        if (stopped) return;
        stopped = true;
        main.post(this::teardown);
    }

    private void teardown() {
        boolean wasJoined = joined;
        RTCEngine currentEngine = engine;
        RTCRoom currentRoom = room;
        engine = null;
        room = null;
        videoStream = audioStream = null;
        joined = false;
        started = false;
        if (currentEngine != null) {
            try {
                currentEngine.setRemoteVideoCanvas("", null);
            } catch (RuntimeException ignored) {
                // The engine may already be invalid; leaving the room is enough.
            }
        }
        if (currentRoom != null) {
            if (wasJoined) currentRoom.leaveRoom();
            currentRoom.destroy();
        }
        if (currentEngine != null) RTCEngine.destroyRTCEngineMulti(currentEngine);
    }

    private void join(JSONObject token) {
        try {
            EngineConfig config = new EngineConfig();
            config.context = context;
            config.appID = token.getString("app_id");
            // The picture is a live desktop/game feed the user drives with a
            // captured mouse, so use the SDK's game-scene media path: lower
            // playback latency than the default communication profile.
            config.isGameScene = true;
            engine = RTCEngine.createRTCEngineMulti(config, engineEvents);
            if (engine == null) {
                callbacks.failed("RTC engine create failed");
                return;
            }
            engine.setPlaybackVolume(100);
            // Desktop audio belongs on the loudspeaker, not the earpiece the
            // communication profile would pick on a phone.
            engine.setDefaultAudioRoute(AudioRoute.AUDIO_ROUTE_SPEAKERPHONE);
            room = engine.createRTCRoom(token.optString("room_id", roomId));
            if (room == null) {
                callbacks.failed("RTC room create failed");
                return;
            }
            room.setRTCRoomEventHandler(roomEvents);
            // This client only watches: it publishes nothing and receives only
            // the streams it subscribes to by name.
            RTCRoomConfig roomConfig = new RTCRoomConfig(
                    ChannelProfile.CHANNEL_PROFILE_COMMUNICATION, LiveMode.LIVE_MODE_CO_HOST, "",
                    false, false, false, false);
            int result = room.joinRoom(token.getString("token"),
                    new UserInfo(token.optString("uid", viewerUid), null), false, roomConfig);
            if (result != 0) {
                callbacks.failed("RTC join failed " + result);
                teardown();
                return;
            }
            joined = true;
            // Ask for what the host already published in case the publish
            // notification fired before the room was ready.
            subscribe(StreamIndex.fromId(display), MediaStreamType.RTC_MEDIA_STREAM_TYPE_VIDEO);
            subscribe(StreamIndex.STREAM_INDEX_MAIN, MediaStreamType.RTC_MEDIA_STREAM_TYPE_AUDIO);
            callbacks.joined();
        } catch (Exception error) {
            Log.w(TAG, "join failed", error);
            callbacks.failed("RTC join failed");
            teardown();
        }
    }

    private void subscribe(StreamIndex index, MediaStreamType type) {
        if (room instanceof RTCRoomEx ex) ex.subscribeStream(hostUid, index, type);
    }

    private void attachVideo(String streamId) {
        if (streamId == null || streamId.isEmpty()) return;
        videoStream = streamId;
        applyCanvas();
    }

    private void applyCanvas() {
        if (engine == null || videoStream == null) return;
        if (surface == null || !surface.isValid()) {
            engine.setRemoteVideoCanvas(videoStream, null);
            return;
        }
        engine.setRemoteVideoCanvas(videoStream,
                new VideoCanvas(surface, VideoCanvas.RENDER_MODE_FIT));
    }

    private void applyVolume() {
        if (engine == null || audioStream == null) return;
        engine.setRemoteAudioPlaybackVolume(audioStream, muted ? 0 : 100);
    }

    private JSONObject fetchToken() {
        HttpURLConnection connection = null;
        try {
            String url = MobileServices.RTC_TOKEN_URL + "?room=" + roomId
                    + "&role=subscribe&uid=" + viewerUid;
            connection = (HttpURLConnection) new URL(url).openConnection();
            connection.setConnectTimeout(5000);
            connection.setReadTimeout(5000);
            if (connection.getResponseCode() != 200) return null;
            try (InputStream stream = connection.getInputStream()) {
                ByteArrayOutputStream body = new ByteArrayOutputStream();
                byte[] buffer = new byte[4096];
                for (int read; (read = stream.read(buffer)) > 0; ) body.write(buffer, 0, read);
                JSONObject json = new JSONObject(body.toString(StandardCharsets.UTF_8.name()));
                return json.optString("token").isEmpty() ? null : json;
            }
        } catch (Exception error) {
            Log.w(TAG, "token request failed", error);
            return null;
        } finally {
            if (connection != null) connection.disconnect();
        }
    }
}
