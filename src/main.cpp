#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTextStream>

#include "color.h"
#include "compare.h"
#include "daemon.h"
#include "engine.h"
#include "render.h"

namespace {

QList<double> numbers(const QStringList& args) {
    QList<double> out;
    static const QRegularExpression re(QStringLiteral("-?\\d+(?:\\.\\d+)?"));
    auto it = re.globalMatch(args.join(' '));
    while (it.hasNext()) out.append(it.next().captured(0).toDouble());
    return out;
}

// re-format all colors of the document for --json <format>
QJsonObject formatDoc(QJsonObject doc, const QString& fmt) {
    QJsonObject colors;
    const QJsonObject src = doc.value("colors").toObject();
    for (const QString& mode : {QStringLiteral("dark"), QStringLiteral("light")}) {
        QJsonObject m;
        const QJsonObject o = src.value(mode).toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            bool ok = false;
            const QString s = iris::formatColor(QColor(it.value().toString()), fmt, &ok);
            m[it.key()] = ok ? s : it.value().toString();
        }
        colors[mode] = m;
    }
    doc["colors"] = colors;
    return doc;
}

}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    app.setApplicationVersion("0.3");
    QTextStream out(stdout), err(stderr);

    QCommandLineParser p;
    p.setApplicationDescription("Iris Theme: Material 3 color generator, template renderer and theme daemon");
    p.addHelpOption();
    p.addVersionOption();
    p.addPositionalArgument("command",
        "image <path> | color hex|rgb|hsl <value...> | daemon | ctl <...> | compare [hex...]");
    p.addOptions({
        {{"c", "config"}, "Config file (default ~/.config/iris-theme/config.toml).", "file"},
        {{"t", "type"}, "Scheme: scheme-expressive, scheme-tonal-spot, scheme-neutral, scheme-fruit-salad, scheme-rainbow.", "scheme"},
        {{"m", "mode"}, "dark | light", "mode"},
        {"contrast", "Contrast from -1.0 to 1.0 (not implemented yet).", "value", "0"},
        {"source-color-index", "Which color of the image to use (see --list-sources).", "n", "0"},
        {"prefer", "darkness | lightness | saturation | less-saturation | value | closest-to-fallback", "how"},
        {"fallback-color", "Used by --prefer closest-to-fallback.", "hex", "#4285f4"},
        {"json", "Print JSON to stdout: hex | hex_stripped | rgb | rgba | hsl | hsla", "format"},
        {{"o", "out"}, "Where to write the shell colors.json (overrides json_out).", "file"},
        {"dry-run", "Do not write files, set the wallpaper or run hooks."},
        {"list-sources", "Print the color candidates of the image and exit."},
        {"list-schemes", "Print the available schemes and exit."},
        {"image", "compare: compare on this image instead of colors.", "path"},
        {"matugen", "compare: the matugen binary.", "path", "matugen"},
        {{"q", "quiet"}, "No output besides errors."},
    });
    p.process(app);

    if (p.isSet("list-schemes")) {
        out << "scheme-expressive\nscheme-tonal-spot\nscheme-neutral\nscheme-fruit-salad\nscheme-rainbow\n"
               "(not implemented yet: scheme-content, scheme-fidelity, scheme-monochrome)\n";
        return 0;
    }

    const QStringList pos = p.positionalArguments();
    const QString cmd = pos.value(0);

    if (cmd == QLatin1String("daemon")) {
        iris::Daemon d(p.value("config"));
        QString e;
        if (!d.start(&e)) { err << "cannot start the daemon: " << e << "\n"; return 1; }
        return app.exec();
    }
    if (cmd == QLatin1String("ctl")) return iris::runCtl(pos.mid(1));
    if (cmd == QLatin1String("compare"))
        return iris::runCompare(pos.mid(1), p.value("image"), p.isSet("type") ? p.value("type") : QString(),
                                p.value("matugen"));

    if (cmd != QLatin1String("image") && cmd != QLatin1String("color")) {
        err << "usage: iris-theme image <path> | color hex|rgb|hsl <value...> | daemon | ctl ... | compare   (--help)\n";
        return 2;
    }
    const bool quiet = p.isSet("quiet");

    // ----- build the request -----
    iris::Request r;
    r.configPath = p.value("config");
    r.jsonOut = p.value("out");
    r.dryRun = p.isSet("dry-run");
    r.prefer = p.value("prefer");
    r.fallback = p.value("fallback-color");
    r.index = p.value("source-color-index").toInt();

    // scheme and mode: flag, then config, then default
    QString cerr;
    const QJsonObject conf =
        iris::loadConfig(r.configPath.isEmpty() ? iris::defaultConfigPath() : iris::expandPath(r.configPath), &cerr)
            .value("config").toObject();
    r.scheme = p.isSet("type") ? p.value("type") : conf.value("default_scheme").toString("scheme-expressive");
    r.mode = p.isSet("mode") ? p.value("mode") : conf.value("default_mode").toString("dark");
    if (p.value("contrast").toDouble() != 0.0 && !quiet)
        err << "note: --contrast is not implemented yet, using 0\n";

    if (cmd == QLatin1String("color")) {
        const QString kind = pos.value(1);
        const QStringList rest = pos.mid(2);
        QColor c;
        if (kind == QLatin1String("hex")) {
            QString h = rest.value(0);
            if (!h.startsWith('#')) h.prepend('#');
            c = QColor(h);
        } else if (kind == QLatin1String("rgb")) {
            const QList<double> n = numbers(rest);
            if (n.size() >= 3) c = QColor(int(n[0]), int(n[1]), int(n[2]));
        } else if (kind == QLatin1String("hsl")) {
            const QList<double> n = numbers(rest);
            if (n.size() >= 3)
                c = QColor::fromHslF(float(std::fmod(n[0], 360.0) / 360.0), float(n[1] / 100.0), float(n[2] / 100.0));
        } else {
            err << "usage: iris-theme color hex|rgb|hsl <value...>\n";
            return 2;
        }
        if (!c.isValid()) { err << "invalid color\n"; return 2; }
        r.color = c.rgb();
    } else {
        r.image = pos.value(1);
        if (p.isSet("list-sources")) {
            QString e;
            const QList<QRgb> cands = iris::sourcesFor(iris::expandPath(r.image), r.prefer, r.fallback, &e);
            if (cands.isEmpty()) { err << e << "\n"; return 1; }
            for (int i = 0; i < cands.size(); ++i) {
                const QRgb c = cands[i];
                out << i << "  \x1b[48;2;" << qRed(c) << ';' << qGreen(c) << ';' << qBlue(c)
                    << "m    \x1b[0m  " << iris::hex(c) << "\n";
            }
            return 0;
        }
    }

    // ----- run -----
    const iris::Result res = iris::generate(r);
    if (!res.ok) { err << res.error << "\n"; return 1; }
    if (!quiet && !p.isSet("json"))
        for (const QString& l : res.log) err << l << "\n";

    // ----- show -----
    if (p.isSet("json")) {
        out << QJsonDocument(formatDoc(res.doc, p.value("json"))).toJson(QJsonDocument::Indented);
    } else if (!quiet) {
        out << "source " << iris::hex(res.source);
        if (res.sourceCount > 1) out << "  (candidate " << res.sourceIndex << " of " << res.sourceCount << ")";
        out << "  " << res.doc.value("scheme").toString() << "  " << r.mode << "\n\n";
        const QJsonObject md3 = res.doc.value("md3").toObject();
        for (auto it = md3.begin(); it != md3.end(); ++it) {
            const QColor c(it.value().toString());
            out << "\x1b[48;2;" << c.red() << ';' << c.green() << ';' << c.blue() << "m    \x1b[0m  "
                << it.key().leftJustified(28) << c.name() << "\n";
        }
    }
    return 0;
}