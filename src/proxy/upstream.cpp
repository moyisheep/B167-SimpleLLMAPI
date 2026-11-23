#include "proxy/upstream.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string_view>

#include "common/log.h"

namespace slapi {
namespace {

constexpr std::size_t kNpos = std::string_view::npos;

bool istarts_with(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
        const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(prefix[i])));
        if (a != b) return false;
    }
    return true;
}

std::string_view trim(std::string_view in) {
    while (!in.empty() && std::isspace(static_cast<unsigned char>(in.front()))) {
        in.remove_prefix(1);
    }
    while (!in.empty() && std::isspace(static_cast<unsigned char>(in.back()))) {
        in.remove_suffix(1);
    }
    return in;
}

} // namespace

struct UpstreamEngine::Job {
    UpstreamRequest                    req;
    std::shared_ptr<UpstreamCallbacks> cb;
    asio::io_context*                  io      = nullptr;
    CURL*                              easy    = nullptr;
    curl_slist*                        slist   = nullptr;
    unsigned long long                 id      = 0;
    int                                status  = 0;
    std::string                        content_type;
    bool                               began   = false;
};

namespace {

std::size_t header_cb(char* buffer, std::size_t size, std::size_t count, void* userdata) {
    auto* job = static_cast<UpstreamEngine::Job*>(userdata);
    const std::size_t total = size * count;

    if (job->cb && istarts_with(std::string_view(buffer, total), "HTTP/")) {
        const std::string_view line(buffer, total);
        const std::size_t sp = line.find(' ');
        if (sp != kNpos && sp + 1 + 3 <= line.size()) {
            job->status = std::atoi(std::string(line.substr(sp + 1, 3)).c_str());
        }
        job->content_type.clear();
    } else if (job->cb && istarts_with(std::string_view(buffer, total), "content-type:")) {
        const std::string_view value = trim(std::string_view(buffer, total).substr(13));
        job->content_type.assign(value);
    }
    return total;
}

std::size_t write_cb(char* buffer, std::size_t size, std::size_t count, void* userdata) {
    auto* job = static_cast<UpstreamEngine::Job*>(userdata);
    const std::size_t total = size * count;
    if (total == 0) return 0;

    // 第一块数据到来时，把状态码和 Content-Type 定下来。
    if (!job->began) {
        job->began = true;
        const int status = job->status > 0 ? job->status : 200;
        std::string ct = job->content_type;
        if (ct.empty()) ct = "text/event-stream; charset=utf-8";

        auto cb = job->cb;
        asio::post(*job->io, [cb, status, ct = std::move(ct)]() mutable {
            if (cb && cb->on_begin) cb->on_begin(status, std::move(ct));
        });
    }

    auto cb = job->cb;
    std::string payload(buffer, total);
    asio::post(*job->io, [cb, payload = std::move(payload)]() mutable {
        if (cb && cb->on_chunk) cb->on_chunk(std::move(payload));
    });

    return total;
}

} // namespace

UpstreamEngine::UpstreamEngine(asio::io_context& io) : io_(io) {}

UpstreamEngine::~UpstreamEngine() { stop(); }

void UpstreamEngine::start() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { thread_main(); });
}

void UpstreamEngine::stop() {
    if (stopping_.exchange(true)) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (multi_) curl_multi_wakeup(multi_);
    }
    if (thread_.joinable()) thread_.join();
}

unsigned long long UpstreamEngine::submit(UpstreamRequest request, CallbacksPtr callbacks) {
    if (stopping_.load()) return 0;

    auto job  = std::make_shared<Job>();
    job->req  = std::move(request);
    job->cb   = std::move(callbacks);
    job->io   = &io_;
    job->id   = next_id_.fetch_add(1, std::memory_order_relaxed);

    const unsigned long long id = job->id;

    std::lock_guard<std::mutex> lock(mutex_);
    pending_.push_back(std::move(job));
    if (multi_) curl_multi_wakeup(multi_);
    return id;
}

void UpstreamEngine::pause(unsigned long long id, bool paused) {
    if (id == 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    pending_pause_.emplace_back(id, paused);
    if (multi_) curl_multi_wakeup(multi_);
}

void UpstreamEngine::cancel(unsigned long long id) {
    if (id == 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    pending_cancel_.push_back(id);
    if (multi_) curl_multi_wakeup(multi_);
}

void UpstreamEngine::thread_main() {
    CURLM* multi = curl_multi_init();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        multi_ = multi;
    }

    std::vector<std::shared_ptr<Job>> active;

    while (!stopping_.load()) {
        std::vector<std::shared_ptr<Job>> incoming;
        std::vector<unsigned long long>   cancels;
        std::vector<std::pair<unsigned long long, bool>> pauses;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            incoming.swap(pending_);
            cancels.swap(pending_cancel_);
            pauses.swap(pending_pause_);
        }

        // 还没进 multi 就被取消的作业，直接结束，别白建连接。
        if (!cancels.empty()) {
            for (auto it = incoming.begin(); it != incoming.end();) {
                if (std::find(cancels.begin(), cancels.end(), (*it)->id) != cancels.end()) {
                    auto cb = (*it)->cb;
                    asio::post(io_, [cb] {
                        if (cb && cb->on_end) cb->on_end(false, -1, "客户端断开");
                    });
                    it = incoming.erase(it);
                } else {
                    ++it;
                }
            }
        }

        for (const auto& job : incoming) {
            CURL* easy = curl_easy_init();
            if (!easy) {
                auto cb = job->cb;
                asio::post(io_, [cb] {
                    if (cb && cb->on_end) cb->on_end(false, 0, "curl easy 初始化失败");
                });
                continue;
            }
            job->easy = easy;

            curl_slist* slist = nullptr;
            for (const auto& [key, value] : job->req.headers) {
                const std::string line = key + ": " + value;
                slist = curl_slist_append(slist, line.c_str());
            }
            job->slist = slist;

            curl_easy_setopt(easy, CURLOPT_URL, job->req.url.c_str());
            curl_easy_setopt(easy, CURLOPT_POST, 1L);
            curl_easy_setopt(easy, CURLOPT_POSTFIELDS,
                             const_cast<char*>(job->req.body.data()));
            curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                             static_cast<curl_off_t>(job->req.body.size()));
            curl_easy_setopt(easy, CURLOPT_HTTPHEADER, slist);
            if (!job->req.proxy.empty()) {
                // 让 curl 按 URL 里的 scheme 认代理类型：http:// / socks5:// / socks5h://
                curl_easy_setopt(easy, CURLOPT_PROXY, job->req.proxy.c_str());
            } else {
                // 直连时显式清掉：libcurl 不会读环境变量，但设成空串能挡掉编译期默认值。
                curl_easy_setopt(easy, CURLOPT_PROXY, "");
            }
            curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &write_cb);
            curl_easy_setopt(easy, CURLOPT_WRITEDATA, job.get());
            curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, &header_cb);
            curl_easy_setopt(easy, CURLOPT_HEADERDATA, job.get());
            curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
            // 流式请求不能设总超时（会切断正常的长输出），只判断"有没有在动"：
            // 30 秒内一个字节都没进来，就当上游卡死，按传输错误处理并换家。
            curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 30L);
            curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
            curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
            curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);

            curl_multi_add_handle(multi, easy);
            active.push_back(job);
        }

        // 已经在 multi 里的取消
        for (unsigned long long id : cancels) {
            auto it = std::find_if(active.begin(), active.end(),
                                   [id](const std::shared_ptr<Job>& j) { return j->id == id; });
            if (it == active.end()) continue;

            std::shared_ptr<Job> job = *it;
            active.erase(it);

            curl_multi_remove_handle(multi, job->easy);
            finish_job(job, CURLE_ABORTED_BY_CALLBACK, true);
            curl_easy_cleanup(job->easy);
            if (job->slist) curl_slist_free_all(job->slist);
            job->easy  = nullptr;
            job->slist = nullptr;
        }

        // 下游积压时的暂停/恢复
        for (const auto& [id, paused] : pauses) {
            auto it = std::find_if(active.begin(), active.end(),
                                   [id](const std::shared_ptr<Job>& j) { return j->id == id; });
            if (it == active.end()) continue;
            curl_easy_pause((*it)->easy, paused ? CURLPAUSE_RECV : CURLPAUSE_CONT);
        }

        int running = 0;
        curl_multi_perform(multi, &running);

        int queued = 0;
        while (CURLMsg* msg = curl_multi_info_read(multi, &queued)) {
            if (msg->msg != CURLMSG_DONE) continue;

            CURL* easy = msg->easy_handle;
            auto it = std::find_if(active.begin(), active.end(),
                                   [easy](const std::shared_ptr<Job>& j) { return j->easy == easy; });
            if (it == active.end()) continue;

            std::shared_ptr<Job> job = *it;
            active.erase(it);

            curl_multi_remove_handle(multi, easy);
            finish_job(job, msg->data.result);
            curl_easy_cleanup(easy);
            if (job->slist) curl_slist_free_all(job->slist);
            job->easy  = nullptr;
            job->slist = nullptr;
        }

        if (!active.empty()) {
            int numfds = 0;
            curl_multi_poll(multi, nullptr, 0, 200, &numfds);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    // 退出前把在途请求统一结束掉，避免下游悬挂。
    for (const auto& job : active) {
        curl_multi_remove_handle(multi, job->easy);
        curl_easy_cleanup(job->easy);
        if (job->slist) curl_slist_free_all(job->slist);

        auto cb = job->cb;
        asio::post(io_, [cb] {
            if (cb && cb->on_end) cb->on_end(false, 0, "服务停止");
        });
    }

    curl_multi_cleanup(multi);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        multi_ = nullptr;
    }
}

void UpstreamEngine::finish_job(const std::shared_ptr<Job>& job, CURLcode result, bool cancelled) {
    const bool ok = (result == CURLE_OK);

    std::string error;
    if (!ok) error = cancelled ? "客户端断开" : curl_easy_strerror(result);

    // status 传 -1 表示是我们主动掐掉的，不是上游的错，上层不该记成上游失败。
    const int         status = cancelled ? -1 : job->status;
    const bool        began  = job->began;
    const std::string ct     = job->content_type;
    auto              cb     = job->cb;

    asio::post(io_, [cb, ok, status, began, ct, error = std::move(error)]() mutable {
        // 没收到任何数据又成功（例如 204 / 空体）时，先补一个头。
        if (ok && !began && cb && cb->on_begin) {
            cb->on_begin(status > 0 ? status : 200,
                         ct.empty() ? std::string("application/json") : ct);
        }
        if (cb && cb->on_end) cb->on_end(ok, status, std::move(error));
    });
}

} // namespace slapi
