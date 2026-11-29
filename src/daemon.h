#pragma once

#include <QHash>
#include <QJsonObject>
#include <QLocalServer>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>

class QLocalSocket;

namespace iris {

class Daemon : public QObject {
    Q_OBJECT

public:
    explicit Daemon(const QString& configPath, QObject* parent = nullptr);
    bool start(QString* error);

private:
    struct State {
        QString image, color;                      // one of the two is the source
        QString scheme = "scheme-expressive";
        QString mode = "dark";
        QString prefer;
        int index = 0;
        bool autoMode = false;
        QStringList disabled;                      // templates switched off from the shell
    };

    void onNewConnection();
    void readFrom(QLocalSocket* s);
    QJsonObject handle(const QJsonObject& msg, QLocalSocket* from);
    QJsonObject stateJson() const;
    QJsonObject applyNow(bool setWallpaper);
    void broadcast();
    void loadState();
    void saveState() const;
    void autoTick();
    QString desiredMode() const;
    bool hasSource() const { return !st_.image.isEmpty() || !st_.color.isEmpty(); }

    QString cfgPath_;
    QLocalServer server_;
    QHash<QLocalSocket*, QByteArray> buf_;
    QSet<QLocalSocket*> subs_;
    State st_;
    bool stateLoaded_ = false;

    QJsonObject lastDoc_;
    QString lastError_, sourceHex_;
    int sourceCount_ = 0;

    QTimer autoTimer_;
    QString lastAutoMode_;
};

int runCtl(const QStringList& args);   // the client side: iris-theme ctl ...

}  // namespace iris