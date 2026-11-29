#include "compare.h"

#include <QColor>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QProcess>
#include <QTextStream>

#include "color.h"
#include "engine.h"

namespace iris {
namespace {

// the first "#rrggbb" found in a JSON value, whatever the nesting
QString firstHex(const QJsonValue& v) {
    if (v.isString()) {
        const QString s = v.toString();
        return s.startsWith('#') ? s.toLower() : QString();
    }
    if (v.isObject()) {
        const QJsonObject o = v.toObject();
        for (const char* k : {"color", "hex", "default"}) {
            const QString s = firstHex(o.value(QLatin1String(k)));
            if (!s.isEmpty()) return s;
        }
        for (auto it = o.begin(); it != o.end(); ++it) {
            const QString s = firstHex(it.value());
            if (!s.isEmpty()) return s;
        }
    }
    return {};
}

// accepts both colors.<mode>.<role> and colors.<role>.<mode>
QMap<QString, QString> rolesOf(const QJsonObject& doc, const QString& mode) {
    QMap<QString, QString> out;
    const QJsonObject colors = doc.value("colors").toObject();
    if (colors.value(mode).isObject()) {
        const QJsonObject m = colors.value(mode).toObject();
        for (auto it = m.begin(); it != m.end(); ++it) out[it.key()] = firstHex(it.value());
    } else {
        for (auto it = colors.begin(); it != colors.end(); ++it)
            out[it.key()] = firstHex(it.value().toObject().value(mode));
    }
    return out;
}

QJsonObject runMatugen(const QString& bin, const QStringList& args, QString* error) {
    QProcess pr;
    pr.start(bin, args);
    if (!pr.waitForStarted(3000)) { *error = "cannot start " + bin; return {}; }
    if (!pr.waitForFinished(60000)) { pr.kill(); *error = "matugen timed out"; return {}; }
    const QByteArray o = pr.readAllStandardOutput();
    const int a = o.indexOf('{'), b = o.lastIndexOf('}');
    if (a < 0 || b <= a) { *error = "no JSON in the matugen output"; return {}; }
    return QJsonDocument::fromJson(o.mid(a, b - a + 1)).object();
}

}  // namespace

int runCompare(const QStringList& hexes, const QString& image, const QString& schemeOpt, const QString& matugen) {
    QTextStream out(stdout), err(stderr);

    QStringList schemes = {"scheme-expressive", "scheme-tonal-spot", "scheme-neutral", "scheme-fruit-salad",
                           "scheme-rainbow"};
    if (!schemeOpt.isEmpty()) schemes = {schemeOpt};

    struct Input { QString label; QRgb source; QStringList args; };
    QList<Input> inputs;
    if (!image.isEmpty()) {
        QString e;
        const QList<QRgb> c = sourcesFor(expandPath(image), "", "#4285f4", &e);
        if (c.isEmpty()) { err << e << "\n"; return 1; }
        inputs.append({"image " + image, c.first(), {"image", expandPath(image), "--source-color-index", "0"}});
    } else {
        QStringList list = hexes;
        if (list.isEmpty())
            list = {"#a82110", "#4285f4", "#00897b", "#f9a825", "#6750a4", "#d81b60", "#2e7d32", "#5d4037"};
        for (const QString& h : std::as_const(list)) {
            const QColor c(h);
            if (!c.isValid()) { err << "invalid color: " << h << "\n"; return 2; }
            inputs.append({h, c.rgb(), {"color", "hex", c.name()}});
        }
    }

    int cases = 0, badCases = 0, roleDiffs = 0;
    for (const Input& in : std::as_const(inputs)) {
        for (const QString& scheme : std::as_const(schemes)) {
            Variant v;
            if (!parseVariant(scheme, &v)) { err << "unknown scheme: " << scheme << "\n"; continue; }

            QStringList args = in.args;
            args << "-t" << scheme << "--json" << "hex" << "--dry-run";
            QString e;
            const QJsonObject theirs = runMatugen(matugen, args, &e);
            if (!e.isEmpty()) { err << e << "\n"; return 1; }

            for (const QString& mode : {QStringLiteral("dark"), QStringLiteral("light")}) {
                const QJsonObject ours = buildScheme(in.source, v, mode == "dark");
                const QMap<QString, QString> t = rolesOf(theirs, mode);

                int compared = 0;
                QStringList diffs;
                for (auto it = ours.begin(); it != ours.end(); ++it) {
                    if (!t.contains(it.key()) || t.value(it.key()).isEmpty()) continue;
                    ++compared;
                    if (it.value().toString().toLower() != t.value(it.key()))
                        diffs << QString("    %1  ours %2  matugen %3")
                                     .arg(it.key().leftJustified(28), it.value().toString(), t.value(it.key()));
                }

                ++cases;
                const QString head = QString("%1  %2  %3  %4")
                                         .arg(in.label.leftJustified(22), scheme.leftJustified(19), mode.leftJustified(5),
                                              compared == 0 ? "no roles compared" : QString("%1/%2 roles").arg(compared - diffs.size()).arg(compared));
                if (diffs.isEmpty() && compared > 0) {
                    out << "ok    " << head << "\n";
                } else {
                    ++badCases;
                    roleDiffs += diffs.size();
                    out << "DIFF  " << head << "\n";
                    for (int i = 0; i < qMin(8, int(diffs.size())); ++i) out << diffs[i] << "\n";
                    if (diffs.size() > 8) out << "    ... and " << diffs.size() - 8 << " more\n";
                }
            }
        }
    }

    out << "\n" << (cases - badCases) << " of " << cases << " cases match exactly";
    if (roleDiffs) out << " (" << roleDiffs << " roles differ)";
    out << "\n";
    return badCases ? 1 : 0;
}

}  // namespace iris