#pragma once

#include <QJsonObject>
#include <QList>
#include <QRgb>
#include <QString>
#include <QStringList>

#include "color.h"

namespace iris {

QString expandPath(QString path);
QString defaultConfigPath();
QJsonObject loadConfig(const QString& path, QString* error);   // a missing file gives an empty config
QStringList templateNames(const QString& configPath);

// ranked source colors of an image (after --prefer ordering)
QList<QRgb> sourcesFor(const QString& imagePath, const QString& prefer, const QString& fallbackHex,
                       QString* error);

struct Request {
    QString image;                   // image path, or empty when a color is used
    QRgb color = 0;
    QString scheme = "scheme-expressive";
    QString mode = "dark";
    int index = 0;
    QString prefer;
    QString fallback = "#4285f4";
    QString configPath;              // empty = default
    QString jsonOut;                 // overrides json_out from the config
    QStringList disabledTemplates;
    bool dryRun = false;
    bool wallpaper = true;           // run [config.wallpaper]
    bool detachHooks = false;        // the daemon must not wait for hooks
};

struct Result {
    bool ok = false;
    QString error;
    QRgb source = 0;
    int sourceIndex = 0, sourceCount = 1;
    QJsonObject doc;                 // mode, scheme, source, image, md3, colors{dark,light} (all #rrggbb)
    QStringList log;                 // "wrote ...", warnings
};

Result generate(const Request& r);

}  // namespace iris