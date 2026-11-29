#include "daemon.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QSaveFile>
#include <QTextStream>
#include <QTime>

#include "engine.h"

namespace iris {
namespace {

QString socketPath() {
    return qEnvironmentVariable("XDG_RUNTIME_DIR", QStringLiteral("/tmp")) + QStringLiteral("/iris-theme.sock");
}
QString statePath() {
    return qEnvironmentVariable("XDG_STATE_HOME", QDir::homePath() + "/.local/state")
           + QStringLiteral("/iris-theme/state.json");
}
int minutesOf(const QString& s, int fallback) {
    const QTime t = QTime::fromString(s.trimmed(), QStringLiteral("H:mm"));
    return t.isValid() ? t.hour() * 60 + t.minute() : fallback;
}

}  // namespace

Daemon::Daemon(const QString& configPath, QObject* parent)
    : QObject(parent),
      cfgPath_(configPath.isEmpty() ? defaultConfigPath() : expandPath(configPath)) {
    autoTimer_.setInterval(30000);
    connect(&autoTimer_, &QTimer::timeout, this, &Daemon::autoTick);
}

bool Daemon::start(QString* error) {
    QLocalServer::removeServer(socketPath());
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server_.listen(socketPath())) {
        *error = server_.errorString();
        return false;
    }
    connect(&server_, &QLocalServer::newConnection, this, &Daemon::onNewConnection);

    loadState();
    QString cerr;
    const QJsonObject conf = loadConfig(cfgPath_, &cerr).value("config").toObject();
    if (!stateLoaded_) {
        st_.scheme = conf.value("default_scheme").toString(st_.scheme);
        st_.mode = conf.value("default_mode").toString(st_.mode);
        st_.autoMode = conf.value("auto").toObject().value("enabled").toBool(false);
    }

    lastAutoMode_ = desiredMode();
    if (st_.autoMode) st_.mode = lastAutoMode_;
    if (hasSource()) applyNow(false);      // sync the system with the saved state, keep the wallpaper as is
    autoTimer_.start();
    return true;
}

// ----- auto day/night (the hyprtheme schedule) -----

QString Daemon::desiredMode() const {
    QString e;
    const QJsonObject au = loadConfig(cfgPath_, &e).value("config").toObject().value("auto").toObject();
    const int darkFrom = minutesOf(au.value("dark_from").toString("18:00"), 18 * 60);
    const int lightFrom = minutesOf(au.value("light_from").toString("07:00"), 7 * 60);
    const QTime now = QTime::currentTime();
    const int m = now.hour() * 60 + now.minute();

    const bool light = lightFrom < darkFrom ? (m >= lightFrom && m < darkFrom)
                                            : !(m >= darkFrom && m < lightFrom);
    return light ? QStringLiteral("light") : QStringLiteral("dark");
}

void Daemon::autoTick() {
    if (!st_.autoMode) return;
    const QString want = desiredMode();
    if (want == lastAutoMode_) return;     // only act at the boundary, so a manual choice stays until then
    lastAutoMode_ = want;
    if (st_.mode == want) return;
    st_.mode = want;
    if (hasSource()) applyNow(false);
    else { saveState(); broadcast(); }
}

// ----- state -----

void Daemon::loadState() {
    QFile f(statePath());
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    if (o.isEmpty()) return;
    stateLoaded_ = true;
    st_.mode = o.value("mode").toString(st_.mode);
    st_.scheme = o.value("scheme").toString(st_.scheme);
    st_.image = o.value("image").toString();
    st_.color = o.value("color").toString();
    st_.prefer = o.value("prefer").toString();
    st_.index = o.value("index").toInt();
    st_.autoMode = o.value("auto").toBool();
    for (const QJsonValue& v : o.value("disabled").toArray()) st_.disabled << v.toString();
}

void Daemon::saveState() const {
    QJsonArray dis;
    for (const QString& n : st_.disabled) dis.append(n);
    const QJsonObject o{{"mode", st_.mode}, {"scheme", st_.scheme}, {"image", st_.image},
                        {"color", st_.color}, {"prefer", st_.prefer}, {"index", st_.index},
                        {"auto", st_.autoMode}, {"disabled", dis}};
    QDir().mkpath(QFileInfo(statePath()).absolutePath());
    QSaveFile f(statePath());
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        f.commit();
    }
}

QJsonObject Daemon::stateJson() const {
    QJsonArray tpls;
    for (const QString& n : templateNames(cfgPath_))
        tpls.append(QJsonObject{{"name", n}, {"enabled", !st_.disabled.contains(n)}});
    return {{"mode", st_.mode}, {"scheme", st_.scheme}, {"image", st_.image}, {"color", st_.color},
            {"index", st_.index}, {"prefer", st_.prefer}, {"auto", st_.autoMode},
            {"source", sourceHex_}, {"source_count", sourceCount_}, {"templates", tpls},
            {"error", lastError_}, {"config", cfgPath_}};
}

QJsonObject Daemon::applyNow(bool setWallpaper) {
    if (!hasSource()) {
        lastError_ = QStringLiteral("no source yet: set an image or a color");
        return {{"ok", false}, {"error", lastError_}};
    }

    Request r;
    r.image = st_.image;
    if (st_.image.isEmpty()) r.color = QColor(st_.color).rgb();
    r.scheme = st_.scheme;
    r.mode = st_.mode;
    r.index = st_.index;
    r.prefer = st_.prefer;
    r.configPath = cfgPath_;
    r.disabledTemplates = st_.disabled;
    r.wallpaper = setWallpaper;
    r.detachHooks = true;

    const Result res = generate(r);
    if (!res.ok) {
        lastError_ = res.error;
        broadcast();
        return {{"ok", false}, {"error", res.error}};
    }
    lastError_.clear();
    lastDoc_ = res.doc;
    sourceHex_ = hex(res.source);
    sourceCount_ = res.sourceCount;
    saveState();
    broadcast();
    return {{"ok", true}};
}

// ----- protocol -----

void Daemon::broadcast() {
    const QByteArray line =
        QJsonDocument(QJsonObject{{"event", "state"}, {"state", stateJson()}}).toJson(QJsonDocument::Compact) + "\n";
    for (QLocalSocket* s : std::as_const(subs_)) s->write(line);
}

void Daemon::onNewConnection() {
    while (QLocalSocket* s = server_.nextPendingConnection()) {
        connect(s, &QLocalSocket::readyRead, this, [this, s] { readFrom(s); });
        connect(s, &QLocalSocket::disconnected, this, [this, s] {
            subs_.remove(s);
            buf_.remove(s);
            s->deleteLater();
        });
    }
}

void Daemon::readFrom(QLocalSocket* s) {
    buf_[s] += s->readAll();
    int nl;
    while ((nl = buf_[s].indexOf('\n')) >= 0) {
        const QByteArray line = buf_[s].left(nl);
        buf_[s].remove(0, nl + 1);
        if (line.trimmed().isEmpty()) continue;

        QJsonParseError pe;
        const QJsonDocument d = QJsonDocument::fromJson(line, &pe);
        QJsonObject reply;
        if (pe.error != QJsonParseError::NoError || !d.isObject())
            reply = {{"ok", false}, {"error", "invalid JSON"}};
        else
            reply = handle(d.object(), s);
        s->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + "\n");
    }
}

QJsonObject Daemon::handle(const QJsonObject& m, QLocalSocket* from) {
    const QString cmd = m.value("cmd").toString();
    QJsonObject extra;
    bool ok = true, doApply = false, setWallpaper = false, changed = false;
    QString error;

    if (cmd == "get") {
        // nothing to change
    } else if (cmd == "subscribe") {
        subs_.insert(from);
    } else if (cmd == "colors") {
        extra["colors"] = lastDoc_;
    } else if (cmd == "sources") {
        QJsonArray list;
        QString e;
        const QList<QRgb> c = st_.image.isEmpty() ? QList<QRgb>() : sourcesFor(st_.image, st_.prefer, "#4285f4", &e);
        for (int i = 0; i < c.size(); ++i) list.append(QJsonObject{{"index", i}, {"hex", hex(c[i])}});
        extra["sources"] = list;
    } else if (cmd == "toggle") {
        st_.mode = st_.mode == QLatin1String("dark") ? "light" : "dark";
        doApply = true;
    } else if (cmd == "reload") {
        doApply = true;
    } else if (cmd == "set") {
        if (m.contains("mode")) {
            const QString v = m.value("mode").toString();
            if (v == QLatin1String("toggle")) st_.mode = st_.mode == QLatin1String("dark") ? "light" : "dark";
            else if (v == QLatin1String("dark") || v == QLatin1String("light")) st_.mode = v;
            else { ok = false; error = "mode must be dark, light or toggle"; }
        }
        if (ok && m.contains("scheme")) {
            Variant v;
            if (parseVariant(m.value("scheme").toString(), &v)) st_.scheme = variantName(v);
            else { ok = false; error = "scheme not available: " + m.value("scheme").toString(); }
        }
        if (ok && m.contains("prefer")) st_.prefer = m.value("prefer").toString();
        if (ok && m.contains("index")) st_.index = m.value("index").toInt();
        if (ok && m.contains("auto")) {
            st_.autoMode = m.value("auto").toBool();
            if (st_.autoMode) { lastAutoMode_ = desiredMode(); st_.mode = lastAutoMode_; }
        }
        doApply = ok && m.value("apply").toBool(true);
        changed = ok;
    } else if (cmd == "image") {
        const QString path = m.value("path").toString();
        if (!QFileInfo::exists(expandPath(path))) { ok = false; error = "no such file: " + path; }
        else {
            st_.image = QFileInfo(expandPath(path)).absoluteFilePath();
            st_.color.clear();
            st_.index = m.value("index").toInt(0);
            if (m.contains("prefer")) st_.prefer = m.value("prefer").toString();
            doApply = true;
            setWallpaper = m.value("wallpaper").toBool(true);
        }
    } else if (cmd == "color") {
        const QColor c(m.value("hex").toString());
        if (!c.isValid()) { ok = false; error = "invalid color"; }
        else { st_.color = c.name(); st_.image.clear(); doApply = true; }
    } else if (cmd == "template") {
        const QString name = m.value("name").toString();
        if (!templateNames(cfgPath_).contains(name)) { ok = false; error = "unknown template: " + name; }
        else {
            st_.disabled.removeAll(name);
            if (!m.value("enabled").toBool(true)) st_.disabled << name;
            doApply = m.value("apply").toBool(true);
            changed = true;
        }
    } else if (cmd == "quit") {
        QCoreApplication::quit();
    } else {
        ok = false;
        error = "unknown command: " + cmd;
    }

    if (ok && doApply) {
        const QJsonObject r = applyNow(setWallpaper);
        ok = r.value("ok").toBool();
        error = r.value("error").toString();
    } else if (ok && changed) {
        saveState();
        broadcast();
    }

    QJsonObject reply = extra;
    reply["ok"] = ok;
    if (!ok) reply["error"] = error;
    reply["state"] = stateJson();
    if (m.contains("id")) reply["id"] = m.value("id");
    return reply;
}

// ----- client: iris-theme ctl ... -----

int runCtl(const QStringList& a) {
    QTextStream out(stdout), err(stderr);
    const QString c = a.value(0, "status");

    QJsonObject req;
    bool watch = false;
    if (c == "status" || c == "get") req["cmd"] = "get";
    else if (c == "toggle" || c == "reload") req["cmd"] = c;
    else if (c == "dark" || c == "light") { req["cmd"] = "set"; req["mode"] = c; }
    else if (c == "auto") { req["cmd"] = "set"; req["auto"] = a.value(1, "on") != QLatin1String("off"); }
    else if (c == "scheme") { req["cmd"] = "set"; req["scheme"] = a.value(1); }
    else if (c == "image") {
        req["cmd"] = "image";
        req["path"] = QFileInfo(expandPath(a.value(1))).absoluteFilePath();
        if (a.size() > 2) req["index"] = a[2].toInt();
    } else if (c == "color") { req["cmd"] = "color"; req["hex"] = a.value(1); }
    else if (c == "watch") { req["cmd"] = "subscribe"; watch = true; }
    else if (c == "raw") req = QJsonDocument::fromJson(a.value(1).toUtf8()).object();
    else {
        err << "usage: iris-theme ctl status | toggle | dark | light | auto [on|off] | scheme <name>\n"
               "                       image <path> [index] | color <hex> | reload | watch | raw '<json>'\n";
        return 2;
    }

    QLocalSocket s;
    s.connectToServer(socketPath());
    if (!s.waitForConnected(500)) {
        err << "the iris-theme daemon is not running (start it with: iris-theme daemon)\n";
        return 1;
    }
    s.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + "\n");
    s.waitForBytesWritten(1000);

    QByteArray buf;
    while (s.waitForReadyRead(watch ? -1 : 120000)) {
        buf += s.readAll();
        int nl;
        while ((nl = buf.indexOf('\n')) >= 0) {
            const QByteArray line = buf.left(nl);
            buf.remove(0, nl + 1);
            out << line << "\n";
            out.flush();
            if (!watch) return QJsonDocument::fromJson(line).object().value("ok").toBool() ? 0 : 1;
        }
    }
    return watch ? 0 : 1;
}

}  // namespace iris