#include "app.h"

#include "client.h"
#include "mainwindow.h"

#include <QApplication>
#include <QIcon>
#include <QMenu>
#include <QSettings>
#include <QSystemTrayIcon>

using namespace Qt::StringLiterals;

namespace bx {

AppController::AppController(QString socket_path, QObject* parent)
    : QObject(parent), socket_(std::move(socket_path)) {
    trayMenu_ = new QMenu();
    trayMenu_->addAction(QIcon::fromTheme(u"system-search"_s), tr("Показать окно"), this, [this] {
        if (MainWindow* w = current()) w->bringToFront();
        else newWindow();
    });
    trayMenu_->addAction(QIcon::fromTheme(u"window-new"_s), tr("Новое окно"), this, [this] { newWindow(current()); });
    trayMenu_->addSeparator();
    trayMenu_->addAction(QIcon::fromTheme(u"application-exit"_s), tr("Выход"), this, &AppController::quit);
    // Сохранённые настройки окон при выходе по сигналу системы (завершение сеанса и т.п.)
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this] {
        for (const auto& w : std::as_const(windows_))
            if (w) w->saveSettings();
    });
    setTrayEnabled(QSettings().value(u"tray/enabled"_s, false).toBool());
}

AppController::~AppController() { delete trayMenu_; }

MainWindow* AppController::current() const {
    if (last_) return last_;
    for (const auto& w : windows_)
        if (w) return w;
    return nullptr;
}

MainWindow* AppController::newWindow(MainWindow* from) {
    // Демон помнит один результат на подключение, поэтому общее подключение окна отбирали бы друг у друга.
    auto* client = new Client(socket_);
    auto* w = new MainWindow(client);
    client->setParent(w);
    w->setAttribute(Qt::WA_DeleteOnClose);
    // Последнее окно при включённом трее прячется, а не закрывается; остальные закрываются как обычно.
    w->hideOnClose = [this] {
        int alive = 0;
        for (const auto& x : std::as_const(windows_)) alive += !x.isNull();
        return !quitting_ && trayEnabled_ && tray_ && alive <= 1;
    };
    w->setTrayOption(trayEnabled_);
    connect(w, &MainWindow::newWindowRequested, this, [this, w] { newWindow(w); });
    connect(w, &MainWindow::quitRequested, this, &AppController::quit);
    connect(w, &MainWindow::trayOptionChanged, this, &AppController::setTrayEnabled);
    connect(w, &MainWindow::activated, this, [this, w] { last_ = w; });
    connect(w, &QObject::destroyed, this, [this] {
        // Почистить список после того, как объект окончательно удалён.
        QMetaObject::invokeMethod(this, [this] {
            windows_.erase(std::remove_if(windows_.begin(), windows_.end(), [](const auto& p) { return p.isNull(); }),
                           windows_.end());
        }, Qt::QueuedConnection);
    });
    windows_ << w;
    last_ = w;
    if (from) {  // новое окно — со смещением от исходного, чтобы было видно, что оно новое
        w->resize(from->size());
        w->move(from->pos() + QPoint(32, 32));
    }
    w->show();
    if (from) w->bringToFront();
    client->connectToDaemon();
    return w;
}

void AppController::handleRequest(const QString& folder, const QString& query, bool has_query) {
    MainWindow* w = current();
    if (!w) w = newWindow();
    w->setFolder(folder);
    if (has_query) w->setQuery(query);
    w->bringToFront();
}

void AppController::setTrayEnabled(bool on) {
    on = on && QSystemTrayIcon::isSystemTrayAvailable();
    trayEnabled_ = on;
    QSettings().setValue(u"tray/enabled"_s, on);
    for (const auto& w : std::as_const(windows_))
        if (w) w->setTrayOption(on);
    // С треем программа живёт и без открытых окон; выход — из меню трея или «Файл → Выход».
    QApplication::setQuitOnLastWindowClosed(!on);
    if (on && !tray_) {
        tray_ = new QSystemTrayIcon(QIcon::fromTheme(u"system-search"_s, qApp->windowIcon()), this);
        tray_->setToolTip(tr("btrfind — поиск файлов"));
        tray_->setContextMenu(trayMenu_);
        connect(tray_, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
            if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick) toggleFromTray();
        });
        tray_->show();
    } else if (!on && tray_) {
        delete tray_;
        tray_ = nullptr;
        // Окна, спрятанные в трей, иначе стали бы недоступны.
        for (const auto& w : std::as_const(windows_))
            if (w && w->isHidden()) w->show();
    }
}

void AppController::toggleFromTray() {
    MainWindow* w = current();
    if (!w) {
        newWindow();
        return;
    }
    if (w->isVisible() && w->isActiveWindow() && !w->isMinimized())
        w->hide();
    else
        w->bringToFront();
}

void AppController::quit() {
    quitting_ = true;
    for (const auto& w : std::as_const(windows_))
        if (w) w->saveSettings();
    QApplication::quit();
}

}  // namespace bx
