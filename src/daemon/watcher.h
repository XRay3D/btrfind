#pragma once
// Живые изменения: fanotify с FAN_MARK_FILESYSTEM на каждую ФС btrfs (метка ставится через
// отсоединённое монтирование верхнего подтома). Каждое событие -> Reconciler::reconcile_name.

#include "btrfs_tree.h"
#include "volume.h"

#include <QObject>
#include <QTimer>

#include <functional>
#include <memory>
#include <string>
#include <vector>

class QSocketNotifier;

namespace bx {

class Watcher : public QObject {
    Q_OBJECT
public:
    // Поиск тома по (uuid ФС, id подтома); вызывается в главном потоке.
    using Resolver = std::function<Volume*(const FsUuid&, uint64_t subvol)>;

    explicit Watcher(Resolver r, QObject* parent = nullptr);
    ~Watcher() override;

    // immediate — события обрабатываются сразу, иначе с небольшой задержкой: пока демон разбирает их,
    // корень тома открыт, и «cp файл /флешка && umount /флешка» получил бы «устройство занято».
    bool watch_fs(const FsUuid& uuid, const std::string& device, bool immediate, std::string& err);
    void unwatch(const FsUuid& uuid);
    // ФС, метка которых исчезла: её размонтировали (и, возможно, уже смонтировали заново).
    std::vector<FsUuid> lost() const;
    bool watching(const FsUuid& uuid) const;
    void drain();  // немедленно обработать все события в очередях
    bool has_deferred(const Volume* v) const;  // есть события тома, ещё не попавшие в индекс

    struct Stats {
        uint64_t events = 0, applied = 0, unknown = 0, overflows = 0;
    } stats;

signals:
    void changed();
    void overflow(QByteArray uuid);
    void unreachable();  // корень тома не открылся — похоже, его отмонтировали

private:
    struct Item {
        Volume* vol;
        uint64_t dir_ino;
        std::vector<char> handle;  // struct file_handle + f_handle
        std::string name;
    };
    struct Group {
        FsUuid uuid{};
        int fan = -1;
        QSocketNotifier* sn = nullptr;
    };
    // Прочитать и применить не больше max_reads порций; true — очередь опустела.
    bool read_events(Group& g, int max_reads);
    void apply_deferred();
    // Применить события; занятые тома (идёт догон/скан) — отложить. true — индекс изменился.
    bool apply(std::vector<Item>& items);

    Resolver resolve_;
    std::vector<Item> deferred_;  // события томов, чей индекс был занят
    QTimer* deferTimer_ = nullptr;
    std::vector<std::unique_ptr<Group>> groups_;
};

}  // namespace bx
