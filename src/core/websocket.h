#pragma once
#include <cstdint>
#include <emscripten/websocket.h>
#include <emscripten/html5.h>
#include <string>
#include <functional>

class WebSocketClient {
public:
    using MessageCallback = std::function<void(const uint8_t*, size_t)>;
    using StatusCallback = std::function<void(const std::string&)>;

    WebSocketClient();
    ~WebSocketClient();

    bool connect(const std::string& url);
    void disconnect();
    // Main-thread driver: no detached timers can outlive this object.
    void tick();
    void format_connection_status(char* text, size_t size) const;
    double last_frame_age_ms() const;
    bool is_connected() const { return is_connected_; }

    // Planned restart: the hub closes with 1001 "restart <eta s>" before a
    // redeploy. While it is pending we retry every 2 s instead of backing off,
    // and the shell shows the early-access banner with a countdown.
    bool planned_restart_active() const;
    double planned_restart_remaining_ms() const;
    // After a planned restart: how long that gap was and how long ago the
    // socket came back (the shell's "back online" note).
    double last_outage_ms() const { return last_outage_ms_; }
    double reconnected_age_ms() const;
    // One-shot: true on the first call after a socket reopened following ANY
    // lost connection, planned or not. from_ms (emscripten_get_now clock) is
    // the last frame the lost socket delivered, so data may be missing from
    // there; planned says the hub announced a restart.
    bool take_reconnect_gap(double& from_ms, bool& planned);

    bool send_text(const std::string& message) const;
    bool send_binary(const std::uint8_t* data, size_t length) const;

    void set_message_callback(MessageCallback callback) {
        message_callback_ = callback;
    }
    void set_status_callback(StatusCallback callback) {
        status_callback_ = callback;
    }

    EMSCRIPTEN_WEBSOCKET_T get_handle() const { return socket_; }

    // How the last socket ended: the browser's close event (code, wasClean,
    // reason) and how long it had been open. Cleared when a socket opens, so a
    // loss with no close event (an error alone, a connect timeout) reads code 0.
    struct CloseInfo {
        int code = 0;
        bool clean = false;
        std::string reason;
        double open_ms = -1;
    };
    const CloseInfo& last_close() const { return last_close_; }

private:
    bool open_socket();
    void release_socket();
    void schedule_retry();
    std::string url_;
    bool reconnect_enabled_ = false;
    double retry_at_ms_ = 0;
    double connecting_at_ms_ = 0;
    double close_pending_at_ms_ = 0;
    double opened_at_ms_ = 0;
    double last_frame_ms_ = -1;
    unsigned retry_count_ = 0;
    double planned_restart_since_ms_ = 0;
    double planned_restart_until_ms_ = 0;
    double reconnected_at_ms_ = 0;
    double last_outage_ms_ = 0;
    double lost_from_ms_ = 0;   // an open socket was lost; data may be missing from here
    double gap_from_ms_ = 0;    // the loss the latest reopen ended, until taken
    bool gap_pending_ = false;
    bool gap_planned_ = false;
    CloseInfo last_close_;
    EMSCRIPTEN_WEBSOCKET_T socket_;
    bool is_connected_;
    MessageCallback message_callback_;
    StatusCallback status_callback_;
    static EM_BOOL on_open(int eventType,
                              const EmscriptenWebSocketOpenEvent* event,
                              void* userData);
    static EM_BOOL on_message(int eventType,
                              const EmscriptenWebSocketMessageEvent* event,
                              void* userData);
    static EM_BOOL on_error(int eventType,
                            const EmscriptenWebSocketErrorEvent* event,
                            void* userData);
    static EM_BOOL on_close(int eventType,
                            const EmscriptenWebSocketCloseEvent* event,
                            void* userData);
};
