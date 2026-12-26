#include "chat-overlay-source.hpp"

#include <obs-module.h>

#include <QApplication>
#include <QByteArray>
#include <QColor>
#include <QDateTime>
#include <QFont>
#include <QImage>
#include <QMetaObject>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QTextDocument>
#include <QTextOption>
#include <QTimer>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>

namespace tiklite {
namespace {

constexpr const char *kOverlaySourceId = "tiklite_chat_overlay";
constexpr const char *kOverlaySourceName = "TikTok Live Chat Overlay";
constexpr size_t kMaxStoredMessages = 50;

constexpr const char *kPropStyle = "style";
constexpr const char *kPropWidth = "width";
constexpr const char *kPropHeight = "height";
constexpr const char *kPropFontSize = "font_size";
constexpr const char *kPropBgOpacity = "bg_opacity";
constexpr const char *kPropMaxMessages = "max_messages";
constexpr const char *kPropFadeSeconds = "fade_seconds";
constexpr const char *kPropShowGifts = "show_gifts";
constexpr const char *kPropShowSocial = "show_social";
constexpr const char *kPropShowJoins = "show_joins";
constexpr const char *kPropTestBtn = "send_test";
constexpr const char *kPropClearBtn = "clear_overlay";

QString pickOverlayUserColor(const QString &name)
{
    static constexpr std::array<const char *, 8> kPalette = {
        "#7dd3fc", // sky
        "#86efac", // green
        "#fcd34d", // amber
        "#f9a8d4", // pink
        "#c4b5fd", // violet
        "#fdba74", // orange
        "#5eead4", // teal
        "#fca5a5", // coral
    };
    uint32_t h = 2166136261u;
    for (QChar ch : name) {
        h ^= ch.unicode();
        h *= 16777619u;
    }
    return QString::fromLatin1(kPalette[h % kPalette.size()]);
}

QString formatCompactCoins(qint64 n)
{
    if (n >= 1000000)
        return QString::number(static_cast<double>(n) / 1000000.0, 'f', 1) + QStringLiteral("M");
    if (n >= 10000)
        return QString::number(static_cast<double>(n) / 1000.0, 'f', 1) + QStringLiteral("K");
    return QString::number(n);
}

struct OverlaySettings {
    QString style = QStringLiteral("bubble"); // "bubble", "transparent", "card"
    int width = 420;
    int height = 520;
    int fontSize = 18;
    int bgOpacity = 72; // 0..100
    int maxMessages = 12;
    int fadeSeconds = 0; // 0 = never auto-hide
    bool showGifts = true;
    bool showSocial = true;
    bool showJoins = false;
};

struct OverlaySourceContext {
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::mutex mu;

    OverlaySettings cfg;
    QByteArray rgbaPixels;
    uint32_t pixelW = 420;
    uint32_t pixelH = 520;
    uint64_t pixelGen = 0;

    // Graphics-thread-only state
    gs_texture_t *texture = nullptr;
    uint32_t texW = 0;
    uint32_t texH = 0;
    uint64_t uploadedGen = 0;

    // UI-thread-only timer for auto-fade when fadeSeconds > 0
    QTimer *fadeTimer = nullptr;
    uint64_t listenerId = 0;

    void scheduleRender();
    void renderOnUiThread();
};

QString buildMessageHtml(const ChatOverlayMessage &msg, bool shadowMode)
{
    const QString safeUser = msg.user.toHtmlEscaped();
    const QString safeText = msg.text.toHtmlEscaped();

    if (shadowMode) {
        if (msg.kind == QStringLiteral("chat")) {
            return QStringLiteral("<span style=\"color:#000000; font-weight:700;\">%1</span>"
                                  "<span style=\"color:#000000;\">: %2</span>")
                .arg(safeUser, safeText);
        }
        if (msg.kind == QStringLiteral("gift")) {
            const QString coins = msg.value > 0
                                      ? QStringLiteral(" (%1 coins)").arg(formatCompactCoins(msg.value))
                                      : QString();
            return QStringLiteral("<span style=\"color:#000000; font-weight:700;\">%1</span>"
                                  "<span style=\"color:#000000;\"> sent %2 x%3%4</span>")
                .arg(safeUser, safeText, QString::number(msg.count), coins.toHtmlEscaped());
        }
        if (msg.kind == QStringLiteral("follow")) {
            return QStringLiteral("<span style=\"color:#000000; font-weight:700;\">%1</span>"
                                  "<span style=\"color:#000000;\"> followed</span>")
                .arg(safeUser);
        }
        if (msg.kind == QStringLiteral("share")) {
            return QStringLiteral("<span style=\"color:#000000; font-weight:700;\">%1</span>"
                                  "<span style=\"color:#000000;\"> shared the live</span>")
                .arg(safeUser);
        }
        return QStringLiteral("<span style=\"color:#000000;\">%1 joined</span>").arg(safeUser);
    }

    if (msg.kind == QStringLiteral("chat")) {
        const QString color = pickOverlayUserColor(msg.user);
        return QStringLiteral("<span style=\"color:%1; font-weight:700;\">%2</span>"
                              "<span style=\"color:#f3f4f6;\">: %3</span>")
            .arg(color, safeUser, safeText);
    }
    if (msg.kind == QStringLiteral("gift")) {
        const QString coins = msg.value > 0
                                  ? QStringLiteral(" (%1 coins)").arg(formatCompactCoins(msg.value))
                                  : QString();
        return QStringLiteral(
                   "<span style=\"color:#fbbf24; font-weight:700;\">%1</span>"
                   "<span style=\"color:#fef3c7;\"> sent <b>%2 x%3</b>%4</span>")
            .arg(safeUser, safeText, QString::number(msg.count), coins.toHtmlEscaped());
    }
    if (msg.kind == QStringLiteral("follow")) {
        return QStringLiteral("<span style=\"color:#4ade80; font-weight:700;\">%1</span>"
                              "<span style=\"color:#dcfce7;\"> followed</span>")
            .arg(safeUser);
    }
    if (msg.kind == QStringLiteral("share")) {
        return QStringLiteral("<span style=\"color:#93c5fd; font-weight:700;\">%1</span>"
                              "<span style=\"color:#dbeafe;\"> shared the live</span>")
            .arg(safeUser);
    }
    return QStringLiteral("<span style=\"color:#cbd5e1;\">%1 joined</span>").arg(safeUser);
}

QColor accentColorForMessage(const ChatOverlayMessage &msg)
{
    if (msg.kind == QStringLiteral("gift"))
        return QColor(QStringLiteral("#fbbf24"));
    if (msg.kind == QStringLiteral("follow"))
        return QColor(QStringLiteral("#4ade80"));
    if (msg.kind == QStringLiteral("share"))
        return QColor(QStringLiteral("#60a5fa"));
    if (msg.kind == QStringLiteral("join"))
        return QColor(QStringLiteral("#94a3b8"));
    return QColor(pickOverlayUserColor(msg.user));
}

void OverlaySourceContext::scheduleRender()
{
    if (!alive->load() || !qApp)
        return;

    std::weak_ptr<std::atomic<bool>> weakAlive = alive;
    QMetaObject::invokeMethod(
        qApp,
        [this, weakAlive]() {
            auto guard = weakAlive.lock();
            if (!guard || !guard->load())
                return;
            renderOnUiThread();
        },
        Qt::QueuedConnection);
}

void OverlaySourceContext::renderOnUiThread()
{
    if (!alive->load())
        return;

    OverlaySettings cfgCopy;
    {
        std::lock_guard<std::mutex> lock(mu);
        cfgCopy = cfg;
    }

    const int width = std::clamp(cfgCopy.width, 200, 1920);
    const int height = std::clamp(cfgCopy.height, 160, 1920);
    const int fontSize = std::clamp(cfgCopy.fontSize, 11, 48);
    const int bgAlpha = std::clamp(cfgCopy.bgOpacity, 0, 100) * 255 / 100;
    const int maxVisible = std::clamp(cfgCopy.maxMessages, 3, 40);
    const qint64 fadeMs = static_cast<qint64>(std::max(0, cfgCopy.fadeSeconds)) * 1000;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    auto allMsgs = ChatOverlayHub::shared().snapshot();
    std::vector<std::pair<ChatOverlayMessage, qreal>> visible;
    visible.reserve(allMsgs.size());

    bool hasActiveFadeItems = false;
    for (const auto &m : allMsgs) {
        if (m.kind == QStringLiteral("gift") && !cfgCopy.showGifts)
            continue;
        if ((m.kind == QStringLiteral("follow") || m.kind == QStringLiteral("share")) &&
            !cfgCopy.showSocial)
            continue;
        if (m.kind == QStringLiteral("join") && !cfgCopy.showJoins)
            continue;

        qreal opacity = 1.0;
        if (fadeMs > 0 && m.timestampMs > 0) {
            const qint64 age = nowMs - m.timestampMs;
            if (age >= fadeMs)
                continue;
            hasActiveFadeItems = true;
            constexpr qint64 kFadeOutTailMs = 1500;
            const qint64 remaining = fadeMs - age;
            if (remaining < kFadeOutTailMs) {
                opacity = std::clamp(static_cast<qreal>(remaining) / kFadeOutTailMs, 0.0, 1.0);
            }
        }
        visible.emplace_back(m, opacity);
    }

    if (static_cast<int>(visible.size()) > maxVisible) {
        visible.erase(visible.begin(),
                      visible.begin() + (static_cast<int>(visible.size()) - maxVisible));
    }

    // Manage lightweight auto-fade timer only when needed (0% CPU when idle or fade disabled)
    if (fadeMs > 0 && hasActiveFadeItems) {
        if (!fadeTimer && qApp) {
            fadeTimer = new QTimer();
            fadeTimer->setInterval(120);
            std::weak_ptr<std::atomic<bool>> weakAlive = alive;
            QObject::connect(fadeTimer, &QTimer::timeout, [this, weakAlive]() {
                auto guard = weakAlive.lock();
                if (!guard || !guard->load())
                    return;
                renderOnUiThread();
            });
        }
        if (fadeTimer && !fadeTimer->isActive()) {
            fadeTimer->start();
        }
    } else if (fadeTimer && fadeTimer->isActive()) {
        fadeTimer->stop();
    }

    // Paint onto premultiplied ARGB32, then convert to straight RGBA8888 for OBS GS_RGBA
    QImage canvas(width, height, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(Qt::transparent);

    if (!visible.empty()) {
        QPainter painter(&canvas);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::TextAntialiasing, true);

        QFont font;
        font.setPixelSize(fontSize);
        font.setStyleStrategy(QFont::PreferAntialias);

        const bool isTransparent = (cfgCopy.style == QStringLiteral("transparent"));
        const bool isCard = (cfgCopy.style == QStringLiteral("card"));

        const int outerPadX = 10;
        const int outerPadBottom = 10;
        const int outerPadTop = 10;
        const int itemGap = std::max(6, fontSize / 3);
        const int padX = isTransparent ? 4 : 12;
        const int padY = isTransparent ? 2 : 8;
        const int accentW = isCard ? 4 : 0;
        const int maxBoxWidth = std::max(80, width - outerPadX * 2);
        const int textMaxWidth = std::max(60, maxBoxWidth - padX * 2 - accentW);

        QTextOption textOpt;
        textOpt.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);

        int cursorY = height - outerPadBottom;

        // Draw newest messages at the bottom, growing upward cleanly
        for (int i = static_cast<int>(visible.size()) - 1; i >= 0; --i) {
            const auto &[msg, itemOpacity] = visible[i];

            QTextDocument doc;
            doc.setDocumentMargin(0);
            doc.setDefaultFont(font);
            doc.setDefaultTextOption(textOpt);
            doc.setTextWidth(textMaxWidth);
            doc.setHtml(buildMessageHtml(msg, false));

            const qreal idealW = std::min(doc.idealWidth(), static_cast<qreal>(textMaxWidth));
            const int textW = std::max(1, static_cast<int>(std::ceil(idealW)));
            const int textH = std::max(1, static_cast<int>(std::ceil(doc.size().height())));

            const int boxW = isCard ? maxBoxWidth
                                    : std::min(maxBoxWidth, textW + padX * 2 + accentW);
            const int boxH = textH + padY * 2;
            const int boxY = cursorY - boxH;
            if (boxY + boxH < outerPadTop) {
                break;
            }

            // Smooth top-edge fade if partially clipped near top
            qreal effectiveOpacity = itemOpacity;
            if (boxY < outerPadTop + 28) {
                const qreal edge = static_cast<qreal>(boxY - outerPadTop) / 28.0;
                effectiveOpacity *= std::clamp(edge, 0.0, 1.0);
            }
            if (effectiveOpacity <= 0.01) {
                break;
            }

            painter.save();
            painter.setOpacity(effectiveOpacity);

            if (!isTransparent && bgAlpha > 0) {
                QColor fillColor = (msg.kind == QStringLiteral("gift"))
                                       ? QColor(42, 32, 12, bgAlpha)
                                       : QColor(16, 18, 24, bgAlpha);
                QColor borderColor = (msg.kind == QStringLiteral("gift"))
                                         ? QColor(251, 191, 36, std::min(210, bgAlpha + 40))
                                         : QColor(255, 255, 255, std::min(48, bgAlpha / 3));

                QPainterPath pill;
                const qreal radius = isCard ? 8.0 : 11.0;
                pill.addRoundedRect(QRectF(outerPadX, boxY, boxW, boxH), radius, radius);
                painter.fillPath(pill, fillColor);
                painter.setPen(QPen(borderColor, 1.0));
                painter.drawPath(pill);

                if (isCard) {
                    painter.save();
                    painter.setClipPath(pill);
                    painter.fillRect(QRectF(outerPadX, boxY, accentW, boxH),
                                     accentColorForMessage(msg));
                    painter.restore();
                }
            }

            const int textX = outerPadX + accentW + padX;
            const int textY = boxY + padY;

            // Crisp dark drop shadow in transparent mode for readability over bright gameplay
            if (isTransparent) {
                QTextDocument shadowDoc;
                shadowDoc.setDocumentMargin(0);
                shadowDoc.setDefaultFont(font);
                shadowDoc.setDefaultTextOption(textOpt);
                shadowDoc.setTextWidth(textMaxWidth);
                shadowDoc.setHtml(buildMessageHtml(msg, true));

                painter.save();
                painter.setOpacity(effectiveOpacity * 0.85);
                painter.translate(textX + 1.5, textY + 2.0);
                shadowDoc.drawContents(&painter);
                painter.restore();
            }

            painter.save();
            painter.translate(textX, textY);
            doc.drawContents(&painter);
            painter.restore();

            painter.restore();
            cursorY = boxY - itemGap;
        }
    }

    QImage rgba = canvas.convertToFormat(QImage::Format_RGBA8888);
    const int byteCount = width * height * 4;
    QByteArray out(byteCount, '\0');
    const int rowBytes = width * 4;
    for (int y = 0; y < height; ++y) {
        std::memcpy(out.data() + y * rowBytes, rgba.constScanLine(y), static_cast<size_t>(rowBytes));
    }

    {
        std::lock_guard<std::mutex> lock(mu);
        rgbaPixels = std::move(out);
        pixelW = static_cast<uint32_t>(width);
        pixelH = static_cast<uint32_t>(height);
        ++pixelGen;
    }
}

void applyObsSettings(OverlaySourceContext *ctx, obs_data_t *settings)
{
    if (!ctx || !settings)
        return;

    OverlaySettings next;
    const char *st = obs_data_get_string(settings, kPropStyle);
    next.style = (st && *st) ? QString::fromUtf8(st) : QStringLiteral("bubble");
    next.width = std::clamp(static_cast<int>(obs_data_get_int(settings, kPropWidth)), 200, 1920);
    next.height = std::clamp(static_cast<int>(obs_data_get_int(settings, kPropHeight)), 160, 1920);
    next.fontSize =
        std::clamp(static_cast<int>(obs_data_get_int(settings, kPropFontSize)), 11, 48);
    next.bgOpacity =
        std::clamp(static_cast<int>(obs_data_get_int(settings, kPropBgOpacity)), 0, 100);
    next.maxMessages =
        std::clamp(static_cast<int>(obs_data_get_int(settings, kPropMaxMessages)), 3, 40);
    next.fadeSeconds =
        std::clamp(static_cast<int>(obs_data_get_int(settings, kPropFadeSeconds)), 0, 300);
    next.showGifts = obs_data_get_bool(settings, kPropShowGifts);
    next.showSocial = obs_data_get_bool(settings, kPropShowSocial);
    next.showJoins = obs_data_get_bool(settings, kPropShowJoins);

    {
        std::lock_guard<std::mutex> lock(ctx->mu);
        ctx->cfg = next;
    }
    ctx->scheduleRender();
}

} // namespace

// ---------- ChatOverlayHub ----------

ChatOverlayHub &ChatOverlayHub::shared()
{
    static ChatOverlayHub hub;
    return hub;
}

void ChatOverlayHub::pushEvent(const QString &kind, const QString &user, const QString &text,
                               qint64 count, qint64 value)
{
    if (kind != QStringLiteral("chat") && kind != QStringLiteral("gift") &&
        kind != QStringLiteral("follow") && kind != QStringLiteral("share") &&
        kind != QStringLiteral("join")) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shuttingDown_)
            return;
        if (messages_.size() >= kMaxStoredMessages) {
            messages_.erase(messages_.begin());
        }
        ChatOverlayMessage m;
        m.kind = kind;
        m.user = user;
        m.text = text;
        m.count = count;
        m.value = value;
        m.timestampMs = QDateTime::currentMSecsSinceEpoch();
        messages_.push_back(std::move(m));
    }
    notifyAll();
}

void ChatOverlayHub::pushTestMessage()
{
    uint32_t idx = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        idx = testSeq_++;
    }
    switch (idx % 4) {
    case 0:
        pushEvent(QStringLiteral("chat"), QStringLiteral("ViewerOne"),
                  QStringLiteral("Halo bang! Overlay chatnya super ringan dan bersih!"));
        break;
    case 1:
        pushEvent(QStringLiteral("gift"), QStringLiteral("Supporter99"), QStringLiteral("Rose"), 5,
                  5);
        break;
    case 2:
        pushEvent(QStringLiteral("follow"), QStringLiteral("NewFollower"), QString());
        break;
    default:
        pushEvent(QStringLiteral("chat"), QStringLiteral("GamerPro"),
                  QStringLiteral("Mantap, lancar banget tanpa Browser Source!"));
        break;
    }
}

void ChatOverlayHub::clear()
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (messages_.empty())
            return;
        messages_.clear();
    }
    notifyAll();
}

void ChatOverlayHub::shutdown()
{
    std::lock_guard<std::mutex> lock(mu_);
    shuttingDown_ = true;
    messages_.clear();
    listeners_.clear();
}

std::vector<ChatOverlayMessage> ChatOverlayHub::snapshot() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return messages_;
}

uint64_t ChatOverlayHub::subscribe(std::function<void()> onChange)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (shuttingDown_)
        return 0;
    const uint64_t id = nextListenerId_++;
    listeners_.emplace_back(id, std::move(onChange));
    return id;
}

void ChatOverlayHub::unsubscribe(uint64_t id)
{
    if (id == 0)
        return;
    std::lock_guard<std::mutex> lock(mu_);
    listeners_.erase(
        std::remove_if(listeners_.begin(), listeners_.end(),
                       [id](const auto &p) { return p.first == id; }),
        listeners_.end());
}

void ChatOverlayHub::notifyAll()
{
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (shuttingDown_)
            return;
        cbs.reserve(listeners_.size());
        for (const auto &p : listeners_) {
            cbs.push_back(p.second);
        }
    }
    for (const auto &cb : cbs) {
        if (cb)
            cb();
    }
}

// ---------- OBS Source Registration ----------

void registerChatOverlaySource()
{
    struct obs_source_info info = {};
    info.id = kOverlaySourceId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO;

    info.get_name = [](void *) -> const char * { return kOverlaySourceName; };

    info.get_defaults = [](obs_data_t *settings) {
        obs_data_set_default_string(settings, kPropStyle, "bubble");
        obs_data_set_default_int(settings, kPropWidth, 420);
        obs_data_set_default_int(settings, kPropHeight, 520);
        obs_data_set_default_int(settings, kPropFontSize, 18);
        obs_data_set_default_int(settings, kPropBgOpacity, 72);
        obs_data_set_default_int(settings, kPropMaxMessages, 12);
        obs_data_set_default_int(settings, kPropFadeSeconds, 0);
        obs_data_set_default_bool(settings, kPropShowGifts, true);
        obs_data_set_default_bool(settings, kPropShowSocial, true);
        obs_data_set_default_bool(settings, kPropShowJoins, false);
    };

    info.get_properties = [](void *) -> obs_properties_t * {
        obs_properties_t *props = obs_properties_create();

        obs_property_t *styleList = obs_properties_add_list(
            props, kPropStyle, "Style", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
        obs_property_list_add_string(styleList, "Chat Bubble", "bubble");
        obs_property_list_add_string(styleList, "Transparent (Text Shadow)", "transparent");
        obs_property_list_add_string(styleList, "Accent Card", "card");

        obs_properties_add_int(props, kPropWidth, "Width (px)", 200, 1920, 10);
        obs_properties_add_int(props, kPropHeight, "Height (px)", 160, 1920, 10);
        obs_properties_add_int(props, kPropFontSize, "Font Size (px)", 11, 48, 1);
        obs_properties_add_int(props, kPropBgOpacity, "Background Opacity (%)", 0, 100, 5);
        obs_properties_add_int(props, kPropMaxMessages, "Max Visible Messages", 3, 40, 1);
        obs_properties_add_int(props, kPropFadeSeconds, "Auto-Hide After (seconds, 0 = off)", 0,
                               300, 5);

        obs_properties_add_bool(props, kPropShowGifts, "Show Gifts");
        obs_properties_add_bool(props, kPropShowSocial, "Show Follows & Shares");
        obs_properties_add_bool(props, kPropShowJoins, "Show Viewer Joins");

        obs_properties_add_button(
            props, kPropTestBtn, "Send Test Message",
            [](obs_properties_t *, obs_property_t *, void *) -> bool {
                ChatOverlayHub::shared().pushTestMessage();
                return false;
            });
        obs_properties_add_button(
            props, kPropClearBtn, "Clear Overlay",
            [](obs_properties_t *, obs_property_t *, void *) -> bool {
                ChatOverlayHub::shared().clear();
                return false;
            });

        return props;
    };

    info.create = [](obs_data_t *settings, obs_source_t *) -> void * {
        auto *ctx = new OverlaySourceContext();
        ctx->listenerId = ChatOverlayHub::shared().subscribe([ctx]() { ctx->scheduleRender(); });
        applyObsSettings(ctx, settings);
        return ctx;
    };

    info.destroy = [](void *data) {
        auto *ctx = static_cast<OverlaySourceContext *>(data);
        if (!ctx)
            return;

        ctx->alive->store(false);
        ChatOverlayHub::shared().unsubscribe(ctx->listenerId);
        ctx->listenerId = 0;

        if (ctx->fadeTimer && qApp) {
            QTimer *timer = ctx->fadeTimer;
            ctx->fadeTimer = nullptr;
            QMetaObject::invokeMethod(
                qApp,
                [timer]() {
                    timer->stop();
                    delete timer;
                },
                Qt::QueuedConnection);
        }

        if (ctx->texture) {
            obs_enter_graphics();
            gs_texture_destroy(ctx->texture);
            ctx->texture = nullptr;
            obs_leave_graphics();
        }

        delete ctx;
    };

    info.update = [](void *data, obs_data_t *settings) {
        applyObsSettings(static_cast<OverlaySourceContext *>(data), settings);
    };

    info.get_width = [](void *data) -> uint32_t {
        auto *ctx = static_cast<OverlaySourceContext *>(data);
        std::lock_guard<std::mutex> lock(ctx->mu);
        return static_cast<uint32_t>(std::clamp(ctx->cfg.width, 200, 1920));
    };

    info.get_height = [](void *data) -> uint32_t {
        auto *ctx = static_cast<OverlaySourceContext *>(data);
        std::lock_guard<std::mutex> lock(ctx->mu);
        return static_cast<uint32_t>(std::clamp(ctx->cfg.height, 160, 1920));
    };

    info.video_render = [](void *data, gs_effect_t *) {
        auto *ctx = static_cast<OverlaySourceContext *>(data);
        if (!ctx)
            return;

        QByteArray uploadPixels;
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t gen = 0;
        {
            std::lock_guard<std::mutex> lock(ctx->mu);
            if (ctx->pixelGen != ctx->uploadedGen && !ctx->rgbaPixels.isEmpty()) {
                uploadPixels = ctx->rgbaPixels;
                w = ctx->pixelW;
                h = ctx->pixelH;
                gen = ctx->pixelGen;
            }
        }

        if (!uploadPixels.isEmpty() && w > 0 && h > 0) {
            if (!ctx->texture || ctx->texW != w || ctx->texH != h) {
                if (ctx->texture) {
                    gs_texture_destroy(ctx->texture);
                    ctx->texture = nullptr;
                }
                ctx->texture = gs_texture_create(w, h, GS_RGBA, 1, nullptr, GS_DYNAMIC);
                ctx->texW = w;
                ctx->texH = h;
            }
            if (ctx->texture) {
                gs_texture_set_image(ctx->texture,
                                     reinterpret_cast<const uint8_t *>(uploadPixels.constData()),
                                     w * 4, false);
                ctx->uploadedGen = gen;
            }
        }

        if (ctx->texture) {
            obs_source_draw(ctx->texture, 0, 0, 0, 0, false);
        }
    };

    obs_register_source(&info);
    blog(LOG_INFO, "[tiklite] Registered native OBS source '%s' (%s, zero WebView).",
         kOverlaySourceName, kOverlaySourceId);
}

} // namespace tiklite
