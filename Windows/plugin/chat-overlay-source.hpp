#pragma once

#include <QString>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace tiklite {

struct ChatOverlayMessage {
    QString kind; // "chat", "gift", "follow", "share", "join"
    QString user;
    QString text;
    qint64 count = 1;
    qint64 value = 0;
    qint64 timestampMs = 0;
};

/// Process-wide thread-safe fan-out hub feeding all "TikTok Live Chat Overlay" OBS sources
/// directly from TikLite's existing WebSocket chat stream (zero extra connections, zero WebView).
class ChatOverlayHub {
public:
    static ChatOverlayHub &shared();

    void pushEvent(const QString &kind, const QString &user, const QString &text,
                   qint64 count = 1, qint64 value = 0);
    void pushTestMessage();
    void clear();
    void shutdown();

    std::vector<ChatOverlayMessage> snapshot() const;

    uint64_t subscribe(std::function<void()> onChange);
    void unsubscribe(uint64_t id);

private:
    ChatOverlayHub() = default;
    void notifyAll();

    mutable std::mutex mu_;
    std::vector<ChatOverlayMessage> messages_;
    std::vector<std::pair<uint64_t, std::function<void()>>> listeners_;
    uint64_t nextListenerId_ = 1;
    uint32_t testSeq_ = 0;
    bool shuttingDown_ = false;
};

void registerChatOverlaySource();

} // namespace tiklite
