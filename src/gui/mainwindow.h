#pragma once

#include "client.h"
#include "history.h"
#include "remove.h"
#include "rename.h"

#include <QCborMap>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QModelIndexList>
#include <QSet>
#include <QTimer>

#include <functional>

class QAbstractItemView;
class QAction;
class QActionGroup;
class QComboBox;
class QLabel;
class QLineEdit;
class QListView;
class QMenu;
class QStackedWidget;
class QTableView;
class QToolButton;

namespace bx {

using namespace Qt::StringLiterals;

class ResultModel;
class ThumbDelegate;
class ThumbnailProvider;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(Client* client, QWidget* parent = nullptr);

    void setFolder(const QString& dir);  // ограничить поиск папкой ("" — везде)
    void setQuery(const QString& q);
    void bringToFront();
    void setVisibleColumns(const QList<int>& columns);  // остальные скрыть
    void saveSettings();
    void setTrayOption(bool on);  // отметить флажок «Сворачивать в трей» (меняется во всех окнах сразу)
    // Решает, спрятать ли окно в трей вместо закрытия (задаёт контроллер приложения).
    std::function<bool()> hideOnClose;

signals:
    void newWindowRequested();
    void quitRequested();
    void trayOptionChanged(bool on);
    void activated();  // окно стало активным — сюда направлять запросы из других запусков

protected:
    void closeEvent(QCloseEvent* e) override;
    void changeEvent(QEvent* e) override;
    void showEvent(QShowEvent* e) override;
    bool eventFilter(QObject* o, QEvent* e) override;

private:
    void buildMenus();
    void runSearch(bool refresh = false);
    // Фоновое обновление: не чаще, чем позволяет стоимость поиска, и только пока окно видно.
    void scheduleRefresh();
    void refreshNow();
    void captureSelection();  // запомнить, какие файлы выделены
    qint64 selectedCount() const;
    void onResult(qint64 id, qint64 total, double ms, const QString& error, const QCborMap& m);
    void onStatus(const QCborMap& m);
    void showContextMenu(QAbstractItemView* v, const QPoint& pos);
    QStringList selectedPaths() const;
    void openSelected();
    void openFolders();
    void copyPaths();
    void copyNames();
    void copyFiles();
    void showProperties();  // Alt+Enter: диалог «Свойства» для выделенных
    QString filterText() const;
    void restoreSelection(int first, int last);
    void renameSelected();
    void undoRename();
    void removeSelected(bool permanent);  // Del — в корзину, Shift+Del — безвозвратно
    void restoreTrash();
    void undoLast();                      // Ctrl+Z: откат последнего переименования или удаления в корзину
    void applyRenamed(const std::vector<RenameDone>& done);  // перенести выделение на новые пути

    // Вид: 0 — таблица, 1…5 — плитка эскизов разного размера
    void setViewMode(int mode);
    QAbstractItemView* currentView() const;
    void fillColumnsMenu(QMenu* m);
    void fillSortMenu(QMenu* m);
    // История
    void commitHistory();
    void fillHistoryMenu(QMenu* m);
    void showHistoryPopup();
    // Строка состояния: всего / выделено
    void updateCountLabel();
    void requestSelectionSum();

    Client* c_;
    ResultModel* model_;
    QLineEdit* edit_;
    QComboBox* filter_;
    QToolButton* folderChip_;
    QAction *aCase_, *aRegex_, *aPath_, *aNoHistory_, *aTray_ = nullptr;
    QStackedWidget* stack_;
    QTableView* view_;
    QListView* grid_;
    ThumbnailProvider* thumbs_;
    ThumbDelegate* tdel_;
    QActionGroup* viewGroup_;
    QList<QAction*> viewActs_;
    QLabel *count_, *daemon_;
    QTimer debounce_, statusTimer_, refreshTimer_, historyTimer_, sumTimer_;
    SearchHistory history_;
    QSet<QString> selPaths_;  // выделение «по файлам», а не по номерам строк
    QString curPath_;
    bool restoring_ = false;
    // selPaths_ отражает выделение. false — выделено слишком много (Ctrl+A) или строки ещё не загружены:
    // пути неизвестны, поэтому до снятия выделения результат не обновляется — иначе строки сдвинулись бы
    // и выделенными оказались другие файлы.
    bool trackSel_ = true;
    std::vector<RenameDone> lastRename_;  // последняя партия — для отмены
    std::vector<TrashedItem> lastTrash_;
    enum class LastOp { None, Rename, Trash } lastOp_ = LastOp::None;
    QString folder_;
    QString sort_ = u"name"_s;
    bool desc_ = false;
    int sortCol_ = 0;
    bool sortDescCol_ = false;
    qint64 pendingId_ = -1;
    bool refresh_ = false;
    bool waiting_ = false;       // ответ на поиск ещё не пришёл
    bool dirty_ = false;         // индекс изменился после показанного результата
    bool staleRetried_ = false;  // устаревшие строки уже вызвали обновление
    QElapsedTimer sinceResult_;
    bool allReady_ = false;
    int viewMode_ = -1;
    int wheelAcc_ = 0;
    // итоги текущего результата и выделения
    qint64 total_ = 0, totalBytes_ = 0, totalFiles_ = 0, totalDirs_ = 0;
    double ms_ = 0;
    QString error_;
    bool timeout_ = false;  // поиск прерван по лимиту времени
    qint64 skipped_ = 0;    // имён, на которых регулярное выражение оказалось слишком сложным
    QStringList busy_;  // тома, индекс которых обновляется: результат по ним неполный
    qint64 sumTag_ = 0;
    qint64 selCount_ = 0, selBytes_ = -1, selFiles_ = 0, selDirs_ = 0;
};

}  // namespace bx
