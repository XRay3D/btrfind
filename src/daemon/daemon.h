#pragma once
// Оркестратор: обнаружение томов, очередь задач (загрузка/скан/догон), точки монтирования,
// сохранение, живые изменения и сервер запросов.

#include "mounts.h"
#include "volume.h"

#include <QCborMap>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <set>
#include <shared_mutex>
#include <string>

class QSocketNotifier;

namespace bx {

class Server;
class Watcher;
struct Access;

class Daemon : public QObject {
    Q_OBJECT
public:
    struct Options {
        QString socket;
        std::string state_dir;
        bool save = true;
        int save_interval_min = 10;
    };

    explicit Daemon(Options o, QObject* parent = nullptr);
    ~Daemon() override;

    bool start();
    void shutdown();  // сохранить индексы перед выходом

    // Тома: индекс в deque = Volume::id. Добавление — под эксклюзивной блокировкой.
    std::shared_mutex volumes_mu;
    std::deque<std::unique_ptr<Volume>> volumes;

    QCborMap status(const Access& access);  // только тома, до которых пользователь может дойти

private:
    enum class Task { Init, CatchUp, Save };
    struct Slot {  // состояние обслуживания тома (только главный поток)
        bool from_mount = false;
        bool busy = false;            // задача тома в очереди или выполняется
        bool catch_up_again = false;  // догон понадобился, пока том был занят
        std::chrono::steady_clock::time_point saved_at = std::chrono::steady_clock::now();
    };

    void discover();
    Volume* find_volume(const FsUuid& uuid, uint64_t subvol);
    Volume* add_volume(const std::string& path, bool from_mount);
    void schedule(Volume* v, Task t, uint64_t save_gen = 0);
    void task_done(Volume* v, Task t, bool ok, bool renumbered, const std::string& msg);
    void watch(Volume* v);
    void retire(Volume* v);  // том исчез: убрать из поиска и освободить память
    void after_ready(Volume* v);
    bool apply_mountpoints(Volume* v);  // false — индекс занят, повторить позже
    void add_nested(Volume* v);
    void maintain(bool final);  // сжатие и сохранение индексов
    void mounts_changed();
    void log(Volume* v, const std::string& msg);

    Options o_;
    Watcher* watcher_ = nullptr;
    Server* server_ = nullptr;
    QThreadPool maint_;  // один поток: задачи томов выполняются по очереди
    QTimer save_timer_;
    QTimer mounts_timer_;
    QSocketNotifier* mounts_sn_ = nullptr;
    int mounts_fd_ = -1;
    std::vector<MountInfo> mounts_;
    std::deque<Slot> slots_;          // по Volume::id; deque: ссылки не портятся при добавлении тома
    std::set<FsUuid> watch_failed_;   // ФС, где fanotify недоступен
    std::atomic<bool> stopping_{false};
};

}  // namespace bx
