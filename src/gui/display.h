#pragma once
// Отображение дат, размеров и прав — по настройкам Dolphin («Настройка Dolphin → Вид → Содержимое»,
// группа [ContentDisplay] в dolphinrc). Изменения подхватываются на лету.

#include <QAtomicInt>
#include <QFileSystemWatcher>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <sys/types.h>

namespace bx {

class DisplaySettings : public QObject {
    Q_OBJECT
public:
    enum class DirSize : quint8 { Count, Content, None };                // DirectorySizeMode
    enum class PermFormat : quint8 { Symbolic, Numeric, Combined };      // UsePermissionsFormat

    static DisplaySettings* instance();  // один на приложение, живёт вместе с qApp

    DirSize dirSize() const { return v_.dirSize; }
    int dirSizeDepth() const { return v_.depth; }
    Qt::TextElideMode elideMode() const { return v_.elide; }

    QString date(qint64 secs) const;
    static QString size(qint64 bytes);
    QString permissions(mode_t mode) const;

signals:
    void changed();

private:
    struct Values {
        bool relativeDates = true;  // умолчания — как в Dolphin
        DirSize dirSize = DirSize::Count;
        PermFormat perm = PermFormat::Symbolic;
        Qt::TextElideMode elide = Qt::ElideMiddle;
        int depth = 10;
        bool operator==(const Values&) const = default;
    };
    explicit DisplaySettings(QObject* parent);
    static Values read();
    void watch();

    Values v_;
    QString file_;
    QFileSystemWatcher watcher_;
    QTimer reload_;
};

// Число объектов в папке или размер её содержимого. Считается в фоне и только для показанных строк.
class DirSizer : public QObject {
    Q_OBJECT
public:
    static DirSizer* instance();
    ~DirSizer() override;

    // Готовый текст; пусто — ещё считается (придёт updated) или папку нельзя прочитать.
    QString text(const QString& path, qint64 mtime);

signals:
    void updated();

private:
    struct Item {
        qint64 mtime = 0, stamp = 0;  // stamp — когда посчитано, мс
        qint64 value = -1;
        bool queued = false;
    };
    struct Job {
        QString path;
        bool content = false;
        int depth = 0;
        int generation = 0;
    };
    explicit DirSizer(QObject* parent);
    void work();  // в рабочем потоке
    void done(const Job& job, qint64 value);

    QHash<QString, Item> cache_;
    QMutex mu_;
    QList<Job> queue_;      // под mu_; последние запрошенные — первыми
    bool running_ = false;  // под mu_
    QAtomicInt generation_ = 0;  // смена настроек отменяет начатое
    QThreadPool pool_;
    QTimer notify_;
};

// Имена файлов — произвольный текст. printable: управляющие символы и смена направления письма видны
// (имя с переводом строки не притворится двумя файлами); rich_text: то же для надписей с HTML.
QString printable(const QString& s);
QString rich_text(const QString& s);
QString plain_tooltip(const QString& s);  // подсказка, которую Qt не примет за HTML

}  // namespace bx
