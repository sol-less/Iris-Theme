#include "engine.h"

#include <algorithm>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSaveFile>

#include "render.h"
#include "toml.h"

namespace iris {

QString expandPath(QString p) {
    if (p == QLatin1String("~")) return QDir::homePath();
    if (p.startsWith(QLatin1String("~/"))) p = QDir::homePath() + p.mid(1);
    return p;
}

QString defaultConfigPath() {
    QString p = qEnvironmentVariable("IRIS_THEME_CONFIG");
    if (p.isEmpty())
        p = qEnvironmentVariable("XDG_CONFIG_HOME", QDir::homePath() + "/.config") + "/iris-theme/config.toml";
    return expandPath(p);
}

QJsonObject loadConfig(const QString& path, QString* error) {
    error->clear();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return parseToml(QString::fromUtf8(f.readAll()), error);
}

QStringList templateNames(const QString& configPath) {
    QString e;
    return loadConfig(configPath, &e).value("templates").toObject().keys();
}

QList<QRgb> sourcesFor(const QString& imagePath, const QString& prefer, const QString& fallbackHex,
                       QString* error) {
    const QImage img(imagePath);
    if (img.isNull()) {
        *error = QStringLiteral("cannot read image: ") + imagePath;
        return {};
    }
    QList<QRgb> cands = extractSources(img, 8);
    const QColor fallback(fallbackHex);

    if (!prefer.isEmpty()) {
        auto key = [&](QRgb c) -> double {
            const Cam cam = fromRgb(c);
            if (prefer == QLatin1String("darkness")) return cam.tone;
            if (prefer == QLatin1String("lightness")) return -cam.tone;
            if (prefer == QLatin1String("saturation")) return -cam.chroma;
            if (prefer == QLatin1String("less-saturation")) return cam.chroma;
            if (prefer == QLatin1String("value")) return -std::max({qRed(c), qGreen(c), qBlue(c)});
            if (prefer == QLatin1String("closest-to-fallback")) {
                const double d = std::abs(cam.hue - fromRgb(fallback.rgb()).hue);
                return std::min(d, 360.0 - d);
            }
            return 0.0;
        };
        std::stable_sort(cands.begin(), cands.end(), [&](QRgb a, QRgb b) { return key(a) < key(b); });
    }
    return cands;
}

namespace {

bool writeAtomic(const QString& path, const QByteArray& bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) >= 0 && f.commit();
}

void runHook(const QString& hook, const QProcessEnvironment& env, bool detached) {
    QProcess pr;
    pr.setProcessEnvironment(env);
    pr.setProgram(QStringLiteral("sh"));
    pr.setArguments({QStringLiteral("-c"), hook});
    if (detached) {
        pr.startDetached();
        return;
    }
    pr.setProcessChannelMode(QProcess::ForwardedChannels);
    pr.start();
    if (!pr.waitForFinished(15000)) {
        pr.kill();
        pr.waitForFinished(1000);
    }
}

QMap<QString, QRgb> toMap(const QJsonObject& o) {
    QMap<QString, QRgb> m;
    for (auto it = o.begin(); it != o.end(); ++it) m[it.key()] = QColor(it.value().toString()).rgb();
    return m;
}

}  // namespace

Result generate(const Request& r) {
    Result res;

    const QString cfgPath = r.configPath.isEmpty() ? defaultConfigPath() : expandPath(r.configPath);
    QString cerr;
    const QJsonObject cfg = loadConfig(cfgPath, &cerr);
    if (!cerr.isEmpty()) {
        res.error = cfgPath + ": " + cerr;
        return res;
    }
    const QJsonObject conf = cfg.value("config").toObject();

    Variant variant;
    if (!parseVariant(r.scheme, &variant)) {
        res.error = "scheme not available: " + r.scheme;
        return res;
    }
    if (r.mode != QLatin1String("dark") && r.mode != QLatin1String("light")) {
        res.error = "mode must be dark or light";
        return res;
    }
    const bool dark = r.mode == QLatin1String("dark");

    // ----- source color -----
    QString imagePath;
    if (!r.image.isEmpty()) {
        imagePath = QFileInfo(expandPath(r.image)).absoluteFilePath();
        QString serr;
        const QList<QRgb> cands = sourcesFor(imagePath, r.prefer, r.fallback, &serr);
        if (cands.isEmpty()) {
            res.error = serr;
            return res;
        }
        res.sourceCount = cands.size();
        res.sourceIndex = qBound(0, r.index, cands.size() - 1);
        res.source = cands.at(res.sourceIndex);
    } else {
        res.source = r.color;
    }

    // ----- scheme and template data -----
    const QJsonObject dk = buildScheme(res.source, variant, true);
    const QJsonObject lt = buildScheme(res.source, variant, false);

    ThemeData data;
    data.mode = r.mode;
    data.image = imagePath;
    data.dark = toMap(dk);
    data.light = toMap(lt);

    const PaletteSet ps = makePalettes(res.source, variant);
    static const int tones[] = {0, 5, 10, 15, 20, 25, 30, 35, 40, 50, 60, 70, 80, 90, 95, 98, 99, 100};
    auto addPalette = [&](const QString& name, const Tonal& t) {
        for (int tone : tones) data.palettes[name][tone] = t.tone(tone);
    };
    addPalette("primary", ps.primary);
    addPalette("secondary", ps.secondary);
    addPalette("tertiary", ps.tertiary);
    addPalette("neutral", ps.neutral);
    addPalette("neutral_variant", ps.neutralVariant);
    addPalette("error", ps.error);

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("IRIS_THEME_MODE", r.mode);
    env.insert("IRIS_THEME_IMAGE", imagePath);
    env.insert("IRIS_THEME_SOURCE", hex(res.source));
    env.insert("IRIS_THEME_SCHEME", variantName(variant));

    res.doc["mode"] = r.mode;
    res.doc["scheme"] = variantName(variant);
    res.doc["source"] = hex(res.source);
    res.doc["image"] = imagePath;
    res.doc["md3"] = dark ? dk : lt;                       // what the shell's Theme reads
    res.doc["colors"] = QJsonObject{{"dark", dk}, {"light", lt}};

    // ----- wallpaper -----
    const QJsonObject wp = conf.value("wallpaper").toObject();
    if (!imagePath.isEmpty() && r.wallpaper && wp.value("set").toBool(false) && !r.dryRun) {
        QStringList args;
        for (const QJsonValue& v : wp.value("arguments").toArray()) args << v.toString();
        args << imagePath;
        QProcess::startDetached(wp.value("command").toString(), args);
    }

    // ----- the shell's colors.json -----
    if (!r.dryRun) {
        QString jsonOut = r.jsonOut;
        if (jsonOut.isEmpty()) jsonOut = qEnvironmentVariable("IRIS_THEME_OUT");
        if (jsonOut.isEmpty() && conf.contains("json_out")) jsonOut = conf.value("json_out").toString();
        else if (jsonOut.isEmpty())
            jsonOut = qEnvironmentVariable("XDG_STATE_HOME", QDir::homePath() + "/.local/state")
                      + "/quickshell/generated/colors.json";
        jsonOut = expandPath(jsonOut);

        if (!jsonOut.isEmpty()) {
            if (!writeAtomic(jsonOut, QJsonDocument(res.doc).toJson(QJsonDocument::Indented))) {
                res.error = "cannot write " + jsonOut;
                return res;
            }
            res.log << "wrote " + jsonOut;
        }
    }

    // ----- templates -----
    const QJsonObject tpls = cfg.value("templates").toObject();
    for (auto it = tpls.begin(); it != tpls.end(); ++it) {
        const QString name = it.key();
        const QJsonObject t = it.value().toObject();
        if (!t.value("enabled").toBool(true) || r.disabledTemplates.contains(name)) continue;

        const QString inPath = expandPath(t.value("input_path").toString());
        const QString outPath = expandPath(t.value("output_path").toString());
        if (inPath.isEmpty() || outPath.isEmpty()) {
            res.log << "template " + name + ": input_path and output_path are required";
            continue;
        }
        QFile f(inPath);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
            res.log << "template " + name + ": cannot read " + inPath;
            continue;
        }

        const QString m = t.value("mode").toString();
        const QString tplMode = (m == QLatin1String("dark") || m == QLatin1String("light")) ? m : r.mode;

        QStringList warnings;
        const QString rendered = renderTemplate(QString::fromUtf8(f.readAll()), data, tplMode, &warnings);
        for (const QString& w : std::as_const(warnings)) res.log << "template " + name + ": " + w;

        if (r.dryRun) {
            res.log << "would write " + outPath;
            continue;
        }

        const QString pre = t.value("pre_hook").toString();
        if (!pre.isEmpty()) runHook(pre, env, r.detachHooks);

        if (!writeAtomic(outPath, rendered.toUtf8())) {
            res.log << "template " + name + ": cannot write " + outPath;
            continue;
        }
        res.log << "wrote " + outPath;

        const QString post = t.value("post_hook").toString();
        if (!post.isEmpty()) runHook(post, env, r.detachHooks);
    }

    res.ok = true;
    return res;
}

}  // namespace iris