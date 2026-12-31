#pragma once
// Сервер запросов: QLocalServer на unix-сокете, по сессии на клиента.
// Клиенты недоверенные: размер запроса, число подключений и одновременных поисков, время поиска
// и объём неотправленных ответов ограничены; поиски разных пользователей не вытесняют друг друга.

#include "protocol.h"
#include "search.h"

#include <QCborMap>
#include <QLocalServer>
#include <QObject>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

class QLocalSocket;

namespace bx {

class Daemon;
class Server;

class Session : public QObject {
    Q_OBJECT
public:
    Session(Daemon& d, Server& server, QLocalSocket* sock, Access access);
    ~Session() override;
    void push(const QCborMap& m);
    void push_changed();  // не копить уведомления, если клиент не читает
    void cancel();
    uint32_t uid() const { return access_.uid; }

private:
    friend class Server;
    struct Request {
        qint64 id = 0;
        std::string text, filter;
        QueryOptions options;
        SortKey key = SortKey::Name;
        bool desc = false;
    };
    // Результат последнего удавшегося поиска; рабочие потоки держат его, даже если сессия закрылась.
    struct Result {
        qint64 id = -1;
        std::vector<Ref> refs;
        std::vector<uint64_t> epochs;  // epoch индекса тома на момент поиска (по id тома)
    };
    struct SumRequest {
        qint64 id = 0, tag = 0;
        Ranges ranges;
    };

    void process();
    void process_later();
    void handle(const QCborMap& m);
    void start_search(const QCborMap& m);
    void run_pending();  // вызывает Server, когда подошла очередь
    void send_rows(const QCborMap& m);
    void start_sum(const QCborMap& m);
    void run_sum();

    Daemon& d_;
    Server& server_;
    QLocalSocket* sock_;
    proto::FrameReader reader_{proto::kMaxRequest};
    bool process_scheduled_ = false;
    bool changed_pending_ = false;
    const Access access_;
    std::optional<Request> pending_;  // ждёт очереди; новый запрос заменяет прежний
    qint64 latest_id_ = -1;
    std::shared_ptr<std::atomic<bool>> cancel_;
    std::shared_ptr<const Result> result_ = std::make_shared<Result>();
    std::optional<SumRequest> pending_sum_;
    bool sum_running_ = false;
};

class Server : public QObject {
    Q_OBJECT
public:
    explicit Server(Daemon& d, QObject* parent = nullptr);
    ~Server() override;
    bool listen(const QString& path, QString& err);
    void notify_changed();  // с задержкой разослать {op:"changed"}
    void shutdown();        // закрыть сокет, отменить и дождаться поисков

private:
    friend class Session;
    void accept(QLocalSocket* sock);
    void enqueue(Session* s);
    void start_searches();
    void run_search_job(uint32_t uid, std::function<void()> job);

    Daemon& d_;
    QLocalServer srv_;
    QString path_;
    QTimer changed_timer_, relisten_timer_;
    std::vector<QPointer<Session>> sessions_;
    std::deque<QPointer<Session>> queue_;
    std::map<uint32_t, int> running_;  // идущих поисков у пользователя
    int running_total_ = 0;
    QThreadPool search_pool_, sum_pool_;
};

}  // namespace bx
