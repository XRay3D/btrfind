#pragma once
// Контроллер приложения: окна поиска (несколько в одном процессе, у каждого своё подключение к демону),
// значок в системном трее и сворачивание в трей вместо закрытия.

#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

class QMenu;
class QSystemTrayIcon;

namespace bx {

class MainWindow;

class AppController : public QObject {
    Q_OBJECT
public:
    explicit AppController(QString socket_path, QObject* parent = nullptr);
    ~AppController() override;

    MainWindow* newWindow(MainWindow* from = nullptr);  // from — рядом с каким окном открыть
    // Запрос из другого запуска btrfind (меню Dolphin, ярлык): в последнее активное окно.
    void handleRequest(const QString& folder, const QString& query, bool has_query);
    bool trayEnabled() const { return trayEnabled_; }

private:
    void setTrayEnabled(bool on);
    void quit();
    MainWindow* current() const;  // последнее активное живое окно
    void toggleFromTray();

    const QString socket_;
    QList<QPointer<MainWindow>> windows_;
    QPointer<MainWindow> last_;
    QSystemTrayIcon* tray_ = nullptr;
    QMenu* trayMenu_ = nullptr;
    bool trayEnabled_ = false;
    bool quitting_ = false;
};

}  // namespace bx
