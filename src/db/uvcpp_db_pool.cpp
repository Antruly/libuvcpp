/**
 * @file src/db/uvcpp_db_pool.cpp
 * @brief `uvcpp_db_pool.h` 的实现。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 控制面和异步热路径分开：
 *
 * ```
 * mu_ / cv_        init/close、同步借还、分片创建；不进入每条异步查询
 * owned_            同步池拥有的连接（在借的 + 空闲的）
 * idle_             同步池的空闲表
 * owned_count_      sync + async 的总名额（CAS 预留，含正在 open 的）
 * async_shard       每个 uv 循环一块：own/free/in_flight + MPSC 无锁待办栈
 * ```
 *
 * 异步查询在分片自己的循环线程上 drain：提交走 Treiber 栈，连接从分片 free
 * 表取，开连接用 `owned_count_` 的 CAS 抢名额；完成时也只动分片自己的状态。
 * 全局锁只在创建分片、init/close 和同步 `acquire/release` 上用。
 *
 * **收尾顺序仍是承重的**：析构第一段必须在 `impl_` 还活着时等 work 相归零，
 * 见 `~uvcpp_db_pool()` 与 `~impl()` 的注释。
 */

#include "db/uvcpp_db_pool.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <db/uvcpp_db.h>
#include <db/uvcpp_db_driver.h>
#include <db/uvcpp_db_raw_internal.h>
#include <db/uvcpp_db_value.h>
#include <handle/uvcpp_loop.h>
#include <req/uvcpp_work.h>

namespace uvcpp {

using steady_tp = std::chrono::steady_clock::time_point;

// ---------------------------------------------------------------------------
// 异步那一套
// ---------------------------------------------------------------------------
//
// 与 `uvcpp_db_async.cpp` 同形，但**不共用实现**：那边的 job 绑一条固定的 client，
// 这边的 job **自己去池子里借一条**、在池线程里还掉。共用的话那个 job 就得同时
// 认识"固定连接"与"从池里借"两种来源，反而更难读。

namespace {

/// 池子上在途的活。**只数 work 相**（碰池子的那一半）：它归零之后池子才敢拆。
/// 回调相（跑在调用方自己的循环上）可能一直不来，不能等 —— 所以不在这里记账。
struct pool_counters {
  std::atomic<size_t> work_in_flight{0};

  // ---- 事务（issue #66）----
  std::atomic<uint64_t> tx_total{0};
  std::atomic<uint64_t> tx_committed{0};
  std::atomic<uint64_t> tx_rolled_back{0};
  std::atomic<uint64_t> tx_failed{0};
  std::atomic<uint64_t> tx_timed_out{0};
  std::atomic<uint64_t> tx_acquire_timeouts{0};
  std::atomic<uint64_t> tx_total_us{0};
  std::atomic<uint64_t> tx_max_us{0};
};

struct pool_job;
using pool_job_ptr = std::shared_ptr<pool_job>;

/// 一条待跑的真异步活。链表节点由提交方分配、消费方释放；节点一旦被
/// `exchange` 摘下来就归消费方，提交方 CAS 成功后不再碰它 —— 所以不需要
/// hazard pointer，也没有 ABA 回收窗口。
struct async_job_node {
  pool_job_ptr job;
  async_job_node* next = nullptr;

  explicit async_job_node(const pool_job_ptr& j) : job(j) {}
};

struct pool_job {
  enum kind_t { K_QUERY, K_QUERY_RAW, K_EXECUTE, K_INSERT, K_TRANSACTION };

  kind_t kind = K_QUERY;
  /// **只在 work 相里有值**。work 跑完就置空 —— 从那一刻起，回调相与池子再无
  /// 关系，池子也就可以先走一步。
  uvcpp_db_pool* pool = nullptr;
  std::string sql;
  uvcpp_db_params params;

  uvcpp_db_status status = uvcpp_db_status::MISUSE;
  uvcpp_db_table table;
  uvcpp_db_raw_result raw;
  int64_t affected = -1;
  uvcpp_db_value last_id;
  std::string error;

  std::weak_ptr<char> alive;  ///< 池子的存活凭证
  std::shared_ptr<pool_counters> counters;

  uvcpp_db_pool::table_cb table_cb_fn;
  uvcpp_db_pool::raw_cb raw_cb_fn;
  uvcpp_db_pool::exec_cb exec_cb_fn;

  // ---- 事务 ----
  uvcpp_db_pool::tx_body tx_body_fn;
  uvcpp_db_pool::tx_cb   tx_cb_fn;
  uvcpp_db_tx_options    tx_opts;
  /// work 相量到的耗时（微秒），回调相只读它。
  uint64_t tx_elapsed_us = 0;
  bool     tx_committed  = false;
  bool     tx_rolled_back = false;
  bool     tx_acquire_timeout = false;
};

/// 一次事务在池线程上的完整跑法：借 → begin → 体 → 提交/回滚 → 还。
///
/// **必须与 `run_pool_job` 共用同一条"还账"收尾**：`work_in_flight` 减一、
/// `job->pool` 置空 —— 漏一条，池子析构就会一直等。
void run_tx_job(const pool_job_ptr& job);

/// 池线程：借 → 干活 → 还。**只碰 job 自己的字段和池子的公开接口**。
void run_pool_job(const pool_job_ptr& job) {
  if (job->kind == pool_job::K_TRANSACTION) {
    run_tx_job(job);
    return;
  }
  uvcpp_db_pool* p = job->pool;
  if (p != nullptr) {
    uvcpp_db_client* c = p->acquire();
    if (c == nullptr) {
      // 借不出（满了超时 / 新开失败）。原因池子已经写进 `last_error()`。
      job->status = uvcpp_db_status::NO_CONNECTION;
      job->error = p->last_error();
      if (job->error.empty()) job->error = "池子借不出连接";
    } else {
      switch (job->kind) {
        case pool_job::K_QUERY:
          job->status = c->query(job->sql, job->params, &job->table);
          break;
        case pool_job::K_QUERY_RAW:
          job->status =
              c->query_raw(job->sql, job->params, &job->raw, &job->error);
          break;
        case pool_job::K_EXECUTE:
          job->status = c->execute(job->sql, job->params, &job->affected);
          break;
        case pool_job::K_INSERT: {
          uvcpp_db_value id;
          job->status = c->insert(job->sql, job->params, &id);
          if (uvcpp_db_ok(job->status)) {
            job->affected = 1;
            job->last_id = std::move(id);
          }
          break;
        }
      }
      if (!uvcpp_db_ok(job->status)) {
        job->error = c->last_error();
        if (job->error.empty()) job->error = uvcpp_db_status_name(job->status);
      }
      // 与代借代还那组同一条规矩：这条连接要是死了就**不还回池子** —— 交给下一个
      // 借的人等于交一颗雷。
      if (job->status == uvcpp_db_status::NOT_CONNECTED) {
        p->discard(c);
      } else {
        p->release(c);
      }
    }
  }
  // 摘掉池子指针 + 还 work 相的那笔账：从这一刻起，这个 job 与那个池子再无关系。
  job->pool = nullptr;
  if (job->counters) job->counters->work_in_flight.fetch_sub(1);
}

void run_tx_job(const pool_job_ptr& job) {
  uvcpp_db_pool* p = job->pool;
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();

  // 唯一的收尾口：记账 + 还 work 相那笔账。**每一条 return 之前都走它**。
  // 回调相故意不算在 `work_in_flight` 里（与其它异步接口同一条），所以池子
  // 可以先走一步，`complete_pool_job` 用存活令牌决定还叫不叫用户。
  const auto settle = [&job, &t0]() {
    const uint64_t us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    job->tx_elapsed_us = us;
    if (job->counters) {
      pool_counters& c = *job->counters;
      c.tx_total.fetch_add(1);
      if (job->tx_committed) c.tx_committed.fetch_add(1);
      if (job->tx_rolled_back) c.tx_rolled_back.fetch_add(1);
      if (!uvcpp_db_ok(job->status)) c.tx_failed.fetch_add(1);
      if (job->status == uvcpp_db_status::TIMEOUT) c.tx_timed_out.fetch_add(1);
      if (job->tx_acquire_timeout) c.tx_acquire_timeouts.fetch_add(1);
      c.tx_total_us.fetch_add(us);
      uint64_t cur = c.tx_max_us.load();
      while (us > cur && !c.tx_max_us.compare_exchange_weak(cur, us)) {
      }
    }
    job->pool = nullptr;
    if (job->counters) job->counters->work_in_flight.fetch_sub(1);
  };

  if (p == nullptr) {
    job->status = uvcpp_db_status::MISUSE;
    job->error  = "池子已经析构";
    settle();
    return;
  }

  uvcpp_db_client* c =
      job->tx_opts.acquire_timeout_ms >= 0
          ? p->acquire(job->tx_opts.acquire_timeout_ms)
          : p->acquire();
  if (c == nullptr) {
    job->status = uvcpp_db_status::NO_CONNECTION;
    job->error  = p->last_error();
    if (job->error.empty()) job->error = "池子借不出连接";
    job->tx_acquire_timeout = true;
    settle();
    return;
  }

  const auto release_conn = [p, c](bool broken) {
    // 与代借代还那组同一条规矩：坏掉的连接不还给下一个人。
    if (broken) {
      p->discard(c);
    } else {
      p->release(c);
    }
  };

  const uvcpp_db_status bst = c->begin();
  if (!uvcpp_db_ok(bst)) {
    job->status = bst;
    job->error  = c->last_error();
    if (job->error.empty()) job->error = uvcpp_db_status_name(bst);
    release_conn(bst == uvcpp_db_status::NOT_CONNECTED);
    settle();
    return;
  }

  uvcpp_db_tx tx(c, job->tx_opts.timeout_ms);
  bool        threw = false;
  std::string throw_msg;
  try {
    if (job->tx_body_fn) job->tx_body_fn(tx);
  } catch (const std::exception& e) {
    threw     = true;
    throw_msg = e.what();
  } catch (...) {
    threw     = true;
    throw_msg = "未知异常类型";
  }

  if (threw) {
    if (!tx.committed() && !tx.rolled_back()) {
      c->rollback();
      job->tx_rolled_back = true;
    } else {
      job->tx_committed = tx.committed();
      if (tx.rolled_back()) job->tx_rolled_back = true;
    }
    job->status = tx.status() != uvcpp_db_status::OK
                      ? tx.status()
                      : uvcpp_db_status::EXEC_FAILED;
    job->error  = "事务体抛异常";
    if (!throw_msg.empty()) job->error += "：" + throw_msg;
    // 体里同时还有一条语句失败时，两边的原因都要留下 —— 只报其中一个会让
    // 另一条线索静默消失。
    if (!tx.error().empty()) job->error += "；" + tx.error();
    release_conn(job->status == uvcpp_db_status::NOT_CONNECTED ||
                 tx.status() == uvcpp_db_status::NOT_CONNECTED);
    settle();
    return;
  }

  if (tx.committed()) {
    job->tx_committed = true;
    job->status       = uvcpp_db_status::OK;
  } else if (tx.rolled_back()) {
    // 显式回滚是调用方的决定，不算失败；事务里之前那条错误仍如实带回去。
    job->tx_rolled_back = true;
    job->status         = tx.status();
    job->error          = tx.error();
  } else if (tx.status() != uvcpp_db_status::OK) {
    // 体里有语句失败、又没显式收尾：回滚。
    c->rollback();
    job->tx_rolled_back = true;
    job->status         = tx.status();
    job->error          = tx.error();
  } else {
    // 正常结束：自动提交。提交失败时再尝试一次回滚（事务可能还开着）。
    const uvcpp_db_status cm = tx.commit();
    if (uvcpp_db_ok(cm)) {
      job->tx_committed = true;
      job->status       = uvcpp_db_status::OK;
    } else {
      c->rollback();
      job->tx_rolled_back = true;
      job->status         = cm;
      job->error          = tx.error();
      if (job->error.empty()) job->error = c->last_error();
      if (job->error.empty()) job->error = uvcpp_db_status_name(cm);
    }
  }

  release_conn(job->status == uvcpp_db_status::NOT_CONNECTED ||
               tx.status() == uvcpp_db_status::NOT_CONNECTED);
  settle();
}

/// 循环线程：交付。池子没了（或析构了）就不调用户回调 —— 与门面同一条契约。
void complete_pool_job(const pool_job_ptr& job, int libuv_status) {
  if (libuv_status != 0) {
    job->status = uvcpp_db_status::MISUSE;
    job->error = std::string("异步工作被 libuv 取消（status=") +
                 std::to_string(libuv_status) + "）";
  }
  std::shared_ptr<char> alive = job->alive.lock();
  if (alive) {
    switch (job->kind) {
      case pool_job::K_QUERY:
        if (job->table_cb_fn) job->table_cb_fn(job->status, job->table);
        break;
      case pool_job::K_QUERY_RAW:
        if (job->raw_cb_fn) job->raw_cb_fn(job->status, job->raw);
        break;
      case pool_job::K_EXECUTE:
      case pool_job::K_INSERT:
        if (job->exec_cb_fn) job->exec_cb_fn(job->status, job->affected);
        break;
      case pool_job::K_TRANSACTION:
        if (job->tx_cb_fn) job->tx_cb_fn(job->status, job->error);
        break;
    }
  }
}

/// 投递失败那一路：回调不来（契约），work 相的账要还。
void fail_pool_job(const pool_job_ptr& job, std::string msg) {
  job->status = uvcpp_db_status::MISUSE;
  job->error = std::move(msg);
  job->pool = nullptr;
  if (job->counters) job->counters->work_in_flight.fetch_sub(1);
}

}  // namespace

// ---------------------------------------------------------------------------
// impl
// ---------------------------------------------------------------------------

struct uvcpp_db_pool::impl {
  struct idle_entry {
    uvcpp_db_client* c = nullptr;
    steady_tp since;
  };

  /// 外层的门面指针。异步 job 要的是一个 `uvcpp_db_pool*`（它调的是**公开**接口 ——
  /// `acquire`/`release`/`discard` 都自己加锁），而 `this` 是 impl。构造时由外层填。
  uvcpp_db_pool* owner_ = nullptr;

  mutable std::mutex mu_;
  std::condition_variable cv_;

  std::string url_;
  std::vector<std::unique_ptr<uvcpp_db_client>> owned_;  ///< 同步池拥有的连接
  std::vector<idle_entry> idle_;                         ///< owned_ 里的空闲子集

  size_t min_ = 1;
  std::atomic<size_t> max_{8};
  int acquire_timeout_ms_ = 5000;
  int idle_timeout_ms_ = 60000;
  bool check_on_acquire_ = false;
  int client_timeout_ms_ = 0;
  /// 控制面（init/close/同步借还）仍在 mu_ 下；异步热路径只读这个原子，
  /// 不再为了看一个布尔值去抢全局锁。
  std::atomic<bool> closed_{true};

  std::string last_error_;
  /// 最近一次 `acquire` 失败该报的返回码：借不出到底是"满了"还是"开不起来"。
  uvcpp_db_status acquire_status_ = uvcpp_db_status::NO_CONNECTION;

  std::atomic<uint64_t> created_total_{0};
  std::atomic<uint64_t> reused_total_{0};
  /// sync + async 一共拥有的连接数（含正在 open 的预留名额）。异步分片
  /// 通过 CAS 预留名额，不再为了 owned_.size() 去拿全局锁。
  std::atomic<size_t> owned_count_{0};
  /// 分片空闲表里的连接数；只用于 size()/in_use()/idle() 的观测。
  std::atomic<size_t> async_free_count_{0};

  // ---- 异步 ----
  std::shared_ptr<char> alive_ = std::make_shared<char>(0);
  std::shared_ptr<pool_counters> counters_ = std::make_shared<pool_counters>();

  // ---- 真异步（不占线程）----
  //
  // 一条在途查询与一条连接是绑死的，而连接上的 `uv_poll` 只能活在**一条**循环
  // 上 ⇒ 连接按循环分片（`shards_`）。分片里的连接都还在 `owned_` 里（所有权
  // 不变），只是**不在 `idle_` 里** —— 于是同步那条借还路径永远看不到它们。
  //
  // 连接一旦空闲就与循环无关（`uv_poll` 是每条查询现建现拆的，不是连接上的
  // 常驻件），所以分片可以把它还回 `idle_`，别的循环再拿走。
  struct async_shard {
    impl* pool = nullptr;
    uvcpp_loop* loop = nullptr;

    /// 跨循环唤醒。**堆上单独一块**：`detach_loop` 之后 libuv 还会碰它，直到
    /// 关闭回调跑完 —— 而那时分片对象已经没了。
    uv_async_t* wake = nullptr;
    std::atomic<bool> wake_ready{false};
    /// 正在用 `uv_queue_work` 把唤醒句柄建起来（建句柄必须在循环线程上）。
    std::atomic<bool> bootstrapping{false};
    std::atomic<bool> closed{false};

    /// 只由循环线程读写；其他线程不碰。
    std::vector<std::unique_ptr<uvcpp_db_client>> owned;  ///< 分片自己的连接
    std::vector<uvcpp_db_client*> free;                   ///< owned 里当前空闲的
    std::vector<std::unique_ptr<uvcpp_db_client>> retired;  ///< 完成栈里不能析构的
    std::atomic<size_t> in_flight{0};                      ///< 在飞的异步查询

    /// MPSC 无锁栈：任何线程 push，只有循环线程 drain。节点不回收进池，
    /// 所以 Treiber 栈的 ABA 不成立（每个节点只发布一次、只会被摘一次）。
    std::atomic<async_job_node*> pending{nullptr};
    std::atomic<size_t> pending_count{0};

    std::weak_ptr<char> alive;
  };

  std::atomic<bool> async_capable_{false};
  std::atomic<bool> native_async_{true};
  std::map<uvcpp_loop*, std::unique_ptr<async_shard>> shards_;

  /// 收尾第一段：断回调、叫醒在等的 `acquire`、**等 work 相归零**。
  ///
  /// **调用点是承重的：必须由 `~uvcpp_db_pool` 在 `impl_` 还活着的时候调，
  /// 不能放回 `~impl()` 里。** 理由见 `uvcpp_db_pool::~uvcpp_db_pool`
  /// 那段注释（`std::unique_ptr` 的析构顺序两个标准库正好相反，放错地方
  /// macOS 上必崩）。这里三步顺序也不能换：
  ///
  /// 1. 断回调 —— 之后跑完的活不再调用户闭包；
  /// 2. 置 `closed_` 并叫醒在等的 `acquire` —— 否则要等到各自的借出超时
  ///    （最长 5 s 一条）；
  /// 3. **等 work 相归零**：还在池线程上的活可能正捏着一条连接，池子不能先拆。
  ///    回调相**不等** —— 那只在调用方自己的循环上，可能永远不来，等它就是死等
  ///    （那也正是 job 在 work 相结束时把 `pool` 置空的原因）。
  ///
  /// 返回之后 `closed_` 为真且 work 相为 0，此后不会再有工作线程碰到本对象。
  void wind_down() {
    alive_.reset();
    {
      std::lock_guard<std::mutex> lk(mu_);
      closed_ = true;
    }
    cv_.notify_all();

    if (counters_) {
      while (counters_->work_in_flight.load() != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  }

  /// 收尾第二段：把连接全放掉（在借的也一起 —— 那些指针当场变成野指针，
  /// 头文件里写明了）。走到这里 work 相已经归零（`wind_down` 的账），
  /// 不会再有人经 `p->acquire()` 那一串摸进来。
  ///
  /// **这里不做那段等待**：`~impl()` 是 `impl_` 那个 `unique_ptr` 的 deleter，
  /// 在 libc++（macOS）上它被调用的时刻成员指针**已经**是 nullptr 了 —— 详见
  /// `uvcpp_db_pool::~uvcpp_db_pool`。
  ~impl() {
    std::lock_guard<std::mutex> lk(mu_);
    idle_.clear();
    owned_.clear();
    // 唤醒句柄还挂在循环上的分片**连对象一起泄漏**：关它要拨循环，而析构时
    // 那些循环多半已经停了（`uv_close` 的回调永远发不出来）。泄漏一个几十字节
    // 的分片，换掉一个"关到一半的句柄指着已释放内存"。要干净就用 `detach_loop`。
    for (auto& kv : shards_) {
      // 分片连接已经不在 owned_ 里了；析构这里必须自己关，否则
      // 每个带 wake 句柄的分片会把 PG 会话一起泄漏到进程退出。
      for (size_t i = 0; i < kv.second->owned.size(); ++i) {
        kv.second->owned[i]->close();
      }
      kv.second->owned.clear();
      kv.second->retired.clear();
      if (kv.second->wake_ready.load(std::memory_order_acquire)) {
        (void)kv.second.release();
      }
    }
    shards_.clear();
  }

  // -- 琐碎 --

  static std::string size_desc(size_t total, size_t max) {
    return std::to_string(total) + "/" + std::to_string(max);
  }

  bool owns_locked(uvcpp_db_client* c) const {
    for (const std::unique_ptr<uvcpp_db_client>& p : owned_) {
      if (p.get() == c) return true;
    }
    return false;
  }

  bool is_idle_locked(uvcpp_db_client* c) const {
    for (const idle_entry& e : idle_) {
      if (e.c == c) return true;
    }
    return false;
  }

  /// 从 owned_ 里摘掉并析构（`unique_ptr` 一 erase，连接就关了）。**调用方持锁**
  /// —— 关连接本身是一次 `sqlite3_close` / `mysql_close` / `PQfinish`，快操作，
  /// 不值得为它解锁。
  void erase_owned_locked(uvcpp_db_client* c) {
    for (auto it = owned_.begin(); it != owned_.end(); ++it) {
      if (it->get() == c) {
        owned_.erase(it);
        release_slot();
        return;
      }
    }
  }

  /// 回收空闲连接。`force` 为真则连没歇够的也收（仍受 `min_` 保底）。
  /// **调用方持锁**。返回关掉几条。
  size_t prune_idle_locked(bool force) {
    if (!force && idle_timeout_ms_ <= 0) return 0;
    size_t closed = 0;
    const steady_tp now = std::chrono::steady_clock::now();
    for (auto it = idle_.begin(); it != idle_.end();) {
      if (owned_.size() <= min_) break;  // 保底：到 min 就不再收了
      const bool old =
          (idle_timeout_ms_ > 0) &&
          (now - it->since >= std::chrono::milliseconds(idle_timeout_ms_));
      if (force || old) {
        uvcpp_db_client* c = it->c;
        it = idle_.erase(it);
        erase_owned_locked(c);
        ++closed;
      } else {
        ++it;
      }
    }
    return closed;
  }

  /// 预留一个连接名额。同步开连接也走它，所以异步分片看到的 `owned_count_`
  /// 已经包含“正在 open”的那一条，不会两条线程同时越过 max。
  bool reserve_slot() {
    size_t cur = owned_count_.load(std::memory_order_relaxed);
    const size_t limit = max_.load(std::memory_order_acquire);
    while (cur < limit) {
      if (owned_count_.compare_exchange_weak(cur, cur + 1,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }

  void release_slot() {
    owned_count_.fetch_sub(1, std::memory_order_acq_rel);
  }

  /// 开一条新的塞进 `owned_`。**返回时 `lk` 仍然是锁着的。** 开的过程在锁外。
  uvcpp_db_status open_into_locked(std::unique_lock<std::mutex>& lk) {
    if (!reserve_slot()) return uvcpp_db_status::NO_CONNECTION;
    const std::string url = url_;
    const int tmo = client_timeout_ms_;
    lk.unlock();

    std::unique_ptr<uvcpp_db_client> c(new uvcpp_db_client());
    if (tmo > 0) c->set_timeout_ms(tmo);  // 必须在 open 之前，才管得到连接阶段
    const uvcpp_db_status st = c->open(url);
    const std::string err = c->last_error();

    lk.lock();
    if (!uvcpp_db_ok(st)) {
      release_slot();
      last_error_ = err.empty() ? uvcpp_db_status_name(st) : err;
      return st;
    }
    owned_.push_back(std::move(c));
    created_total_.fetch_add(1, std::memory_order_relaxed);
    return uvcpp_db_status::OK;
  }

  /// 借一条。返回 nullptr 时 `acquire_status_` 与 `last_error_` 已经填好。
  /// **调用方持锁**（内部会按需解锁再锁）。
  uvcpp_db_client* acquire_locked(std::unique_lock<std::mutex>& lk, int timeout_ms) {
    if (closed_) {
      acquire_status_ = uvcpp_db_status::MISUSE;
      last_error_ = "池子没有 init（或已 close）";
      return nullptr;
    }
    const bool forever = (timeout_ms < 0);
    const steady_tp deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0);

    for (;;) {
      prune_idle_locked(false);

      if (!idle_.empty()) {
        uvcpp_db_client* c = idle_.back().c;
        idle_.pop_back();
        reused_total_.fetch_add(1, std::memory_order_relaxed);
        const bool check = check_on_acquire_;
        lk.unlock();
        // 健康检查按需：默认关着（ping 一次约 20 µs，每次借出都付会把池子省下的
        // 那部分吃回去）。开着的时候宁可多等这一次 ping，也不把死连接交出去。
        const bool alive = !check || uvcpp_db_ok(c->ping());
        lk.lock();
        if (alive) {
          acquire_status_ = uvcpp_db_status::OK;
          return c;
        }
        // 死了：**丢掉、不回空闲表**，把名额让出来。
        put_back_locked(c, true);
        continue;  // 再走一遍：也许还有别的空闲的，也许能新开一条
      }

      if (owned_count_.load(std::memory_order_acquire) <
          max_.load(std::memory_order_acquire)) {
        const uvcpp_db_status st = open_into_locked(lk);
        if (uvcpp_db_ok(st)) {
          acquire_status_ = uvcpp_db_status::OK;
          return owned_.back().get();  // 刚开出来的直接算借出，不进空闲表
        }
        if (st == uvcpp_db_status::NO_CONNECTION) {
          // 另一条线程刚好把最后一个名额拿走了：回到等待分支，不把它
          // 当成 OPEN_FAILED（连接本身没有问题）。
        } else {
          acquire_status_ = uvcpp_db_status::OPEN_FAILED;
          return nullptr;
        }
      }

      // 到上限了，等别人还。
      if (timeout_ms == 0) {
        acquire_status_ = uvcpp_db_status::NO_CONNECTION;
        last_error_ =
            "池子已满（" + size_desc(owned_count_.load(), max_.load()) + "）且借出超时为 0";
        return nullptr;
      }
      const bool timed_out =
          forever ? (cv_.wait(lk), false)
                  : (cv_.wait_until(lk, deadline) == std::cv_status::timeout);
      if (timed_out) {
        acquire_status_ = uvcpp_db_status::NO_CONNECTION;
        last_error_ = "借出超时 " + std::to_string(timeout_ms) + " ms：池子 " +
                      size_desc(owned_count_.load(), max_.load()) + " 全在外借";
        return nullptr;
      }
      // 被叫醒之后整个重判一遍：closed_ 可能变了，也可能空出一条。
    }
  }

  /// 借一条、并**在同一次持锁里**把它失败时的返回码带出来。代借代还那组用它 ——
  /// 读 `acquire_status_` 必须与 `acquire_locked` 同锁，否则别的线程刚好又借了一次
  /// 就会把它改掉，这里报出来的码就成了别人的。
  uvcpp_db_status acquire_guarded(uvcpp_db_client** out) {
    std::unique_lock<std::mutex> lk(mu_);
    *out = acquire_locked(lk, acquire_timeout_ms_);
    return *out != nullptr ? uvcpp_db_status::OK : acquire_status_;
  }

  /// 归还 / 丢弃的公共部分。**调用方持锁**。
  void put_back_locked(uvcpp_db_client* c, bool bad) {
    if (c == nullptr) return;
    if (!owns_locked(c)) {
      last_error_ = "release/discard 了一个不属于本池的指针（no-op）";
      return;
    }
    if (is_idle_locked(c)) {
      last_error_ = "重复 release（no-op）";
      return;
    }
    if (bad || closed_) {
      // 坏掉的连接，或者池子已经关了：直接释放，把名额让出来。
      erase_owned_locked(c);
      cv_.notify_all();  // 名额腾出来了，等在超时边上的线程可以新开一条
      return;
    }
    idle_entry e;
    e.c = c;
    e.since = std::chrono::steady_clock::now();
    idle_.push_back(e);
    cv_.notify_one();  // **先入表、再唤醒**：反了就是丢唤醒
    prune_idle_locked(false);
  }

  // -- 异步投递 --

  int launch(const pool_job_ptr& job, uvcpp_loop* loop) {
    uvcpp_work* w = nullptr;
    try {
      w = new uvcpp_work();
    } catch (...) {
      fail_pool_job(job, "分配 uvcpp_work 失败");
      return UV_ENOMEM;
    }
    w->set_self_free(true);

    int rc = 0;
    try {
      rc = w->queue_work(loop, [job](uvcpp_work*) { run_pool_job(job); },
                         [job](uvcpp_work*, int status) {
                           complete_pool_job(job, status);
                         });
    } catch (...) {
      // `queue_work` 抛的是裸 `const char*`（loop 为空、或同一个 work 被复用）。
      rc = UV_EINVAL;
    }
    if (rc != 0) {
      w->set_self_free(false);
      delete w;
      fail_pool_job(job, std::string("投递异步工作失败（libuv ") +
                                 std::to_string(rc) + "）");
    }
    return rc;
  }

  /// 记 work 相那一笔账、**与 closed_ 的检查在同一把锁里**（否则"检查过 closed_
  /// 但还没记账"的窗口正好撞上析构，析构会在活儿还没跑时就拆掉池子），然后投出去。
  /// job 由两个闭包共同持有（shared_ptr），调用方不用管它的生死。
  int submit_job(const pool_job_ptr& job, uvcpp_loop* loop) {
    if (loop == nullptr) return UV_EINVAL;
    // 真异步那条路：后端自带异步协议时走它，**不占线程**。
    //
    // `insert` 不在这条路上：它要「执行 + 取 lastval()」两次往返，而这条路的
    // 完成回调只交一张结果表。它仍走线程池 —— 这一点在头文件里写明了。
    // `insert` 与 `transaction` 不走真异步：前者要两次往返，后者是一整段
    // 阻塞的会话（begin/体/commit），真异步那条路根本没有这个形状。
    if (job->kind != pool_job::K_INSERT &&
        job->kind != pool_job::K_TRANSACTION && native_async_ &&
        async_capable_.load()) {
      return submit_native(job, loop);
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (closed_) return UV_EINVAL;
      job->pool = owner_;
      job->counters = counters_;
      job->alive = alive_;
      counters_->work_in_flight.fetch_add(1);
    }
    return launch(job, loop);
  }

  // -- 真异步 --
  //
  // 热路径上不再有全局互斥量：
  //   * 每个循环一个 shard，shard 自己的 owned/free/in_flight 只由该循环线程
  //     读写；
  //   * 提交队列是 MPSC Treiber 栈，节点一次发布、一次摘取，不回收，因此没有
  //     ABA 问题，也不需要 hazard pointer；
  //   * 连接名额是 owned_count_ 的 CAS，开连接失败才回退到控制面的 last_error_；
  //   * 全局 mu_ 只用来创建/查找 shard、init/close 和同步借还，不再进入每条
  //     异步查询。

  static void wake_close_cb(uv_handle_t* h) {
    delete reinterpret_cast<uv_async_t*>(h);
  }

  static void wake_cb(uv_async_t* h) {
    async_shard* s = static_cast<async_shard*>(h->data);
    // 池子已经销毁、而这条循环还活着：句柄还挂在循环上（析构时我们故意泄漏
    // 分片，见 ~impl），这里什么都不做就对了。
    if (!s->alive.lock()) return;
    s->pool->on_wake(s);
  }

  struct boot_req {
    uv_work_t req;
    impl* pool = nullptr;
    async_shard* shard = nullptr;
  };

  static void boot_work(uv_work_t* /*req*/) {}

  static void boot_after(uv_work_t* req, int /*status*/) {
    boot_req* b = static_cast<boot_req*>(req->data);
    impl* p = b->pool;
    async_shard* s = b->shard;
    delete b;
    p->on_bootstrap(s);
  }

  async_shard* shard_locked(uvcpp_loop* loop) {
    auto it = shards_.find(loop);
    if (it != shards_.end()) return it->second.get();
    std::unique_ptr<async_shard> s(new async_shard());
    s->pool = this;
    s->loop = loop;
    s->alive = alive_;
    async_shard* raw = s.get();
    shards_[loop] = std::move(s);
    return raw;
  }

  // thread-local：只有在本分片的循环线程上才会被 mark_owner 置真。这样
  // submit_native() 的热路径既不用比较 uv_thread_t，也不用抢 mu_。
  using shard_key = std::pair<const impl*, uvcpp_loop*>;
  static std::map<shard_key, bool>& tl_owner_map() {
    static thread_local std::map<shard_key, bool> m;
    return m;
  }
  static std::map<shard_key, async_shard*>& tl_shard_map() {
    static thread_local std::map<shard_key, async_shard*> m;
    return m;
  }

  bool is_owner(uvcpp_loop* loop) const {
    const shard_key key(this, loop);
    std::map<shard_key, bool>& m = tl_owner_map();
    std::map<shard_key, bool>::const_iterator it = m.find(key);
    return it != m.end() && it->second;
  }

  void mark_owner(uvcpp_loop* loop, async_shard* s) {
    const shard_key key(this, loop);
    tl_owner_map()[key] = true;
    tl_shard_map()[key] = s;
  }

  void forget_owner(uvcpp_loop* loop) {
    const shard_key key(this, loop);
    tl_owner_map().erase(key);
    tl_shard_map().erase(key);
  }

  async_shard* shard_for_submit(uvcpp_loop* loop) {
    if (is_owner(loop)) {
      const shard_key key(this, loop);
      std::map<shard_key, async_shard*>::iterator it = tl_shard_map().find(key);
      if (it != tl_shard_map().end() && it->second) return it->second;
    }
    std::lock_guard<std::mutex> lk(mu_);
    return shard_locked(loop);
  }

  /// MPSC 入队。节点由调用方分配；分配失败按投递失败处理。
  bool push_job(async_shard* s, const pool_job_ptr& job) {
    async_job_node* n = new (std::nothrow) async_job_node(job);
    if (n == nullptr) return false;
    // 先把数量记上、再发布节点：消费方可能在 CAS 成功后立刻 exchange，
    // 若计数在发布之后才加，take_jobs 会短暂看到“有节点但计数为 0”。
    s->pending_count.fetch_add(1, std::memory_order_relaxed);
    async_job_node* old = s->pending.load(std::memory_order_relaxed);
    do {
      n->next = old;
    } while (!s->pending.compare_exchange_weak(
        old, n, std::memory_order_release, std::memory_order_relaxed));
    return true;
  }

  /// 只在分片循环线程上调用。返回的 vector 拥有这一批 job。
  std::vector<pool_job_ptr> take_jobs(async_shard* s) {
    async_job_node* n = s->pending.exchange(nullptr, std::memory_order_acquire);
    std::vector<pool_job_ptr> jobs;
    while (n != nullptr) {
      async_job_node* next = n->next;
      jobs.push_back(std::move(n->job));
      delete n;
      n = next;
    }
    if (!jobs.empty()) {
      s->pending_count.fetch_sub(jobs.size(), std::memory_order_relaxed);
    }
    return jobs;
  }

  void retire_conn(async_shard* s, uvcpp_db_client* c) {
    for (size_t i = 0; i < s->free.size(); ++i) {
      if (s->free[i] == c) {
        s->free.erase(s->free.begin() + static_cast<std::ptrdiff_t>(i));
        async_free_count_.fetch_sub(1, std::memory_order_relaxed);
        break;
      }
    }
    for (size_t i = 0; i < s->owned.size(); ++i) {
      if (s->owned[i].get() == c) {
        c->close();
        s->retired.push_back(std::move(s->owned[i]));
        s->owned.erase(s->owned.begin() + static_cast<std::ptrdiff_t>(i));
        release_slot();
        return;
      }
    }
  }

  void reap_retired(async_shard* s) { s->retired.clear(); }

  /// 取一条分片连接。返回 OK 时 *out 有效；NO_CONNECTION 表示名额满了，
  /// 应该把 job 留到下次；OPEN_FAILED 表示新连接打不开。
  uvcpp_db_status acquire_shard_conn(async_shard* s, uvcpp_db_client** out) {
    *out = nullptr;
    if (!s->free.empty()) {
      *out = s->free.back();
      s->free.pop_back();
      async_free_count_.fetch_sub(1, std::memory_order_relaxed);
      reused_total_.fetch_add(1, std::memory_order_relaxed);
      return uvcpp_db_status::OK;
    }
    if (!reserve_slot()) return uvcpp_db_status::NO_CONNECTION;

    std::unique_ptr<uvcpp_db_client> c(new (std::nothrow) uvcpp_db_client());
    if (!c) {
      release_slot();
      return uvcpp_db_status::OPEN_FAILED;
    }
    if (client_timeout_ms_ > 0) c->set_timeout_ms(client_timeout_ms_);
    const uvcpp_db_status st = c->open(url_);
    if (!uvcpp_db_ok(st)) {
      release_slot();
      std::lock_guard<std::mutex> lk(mu_);
      last_error_ = c->last_error().empty()
                        ? uvcpp_db_status_name(st)
                        : c->last_error();
      return uvcpp_db_status::OPEN_FAILED;
    }
    created_total_.fetch_add(1, std::memory_order_relaxed);
    s->owned.push_back(std::move(c));
    *out = s->owned.back().get();
    return uvcpp_db_status::OK;
  }

  /// 一个分片的待办全部以失败交付。调用方不能持锁。
  void fail_shard_pending(async_shard* s, uvcpp_db_status st,
                          const std::string& err) {
    std::vector<pool_job_ptr> jobs = take_jobs(s);
    for (size_t i = 0; i < jobs.size(); ++i) {
      jobs[i]->status = st;
      jobs[i]->error = err;
      jobs[i]->pool = nullptr;
      if (jobs[i]->counters) jobs[i]->counters->work_in_flight.fetch_sub(1);
      complete_pool_job(jobs[i], 0);
    }
  }

  /// 在 `loop` 的线程上把唤醒句柄建起来，然后开工。
  void on_bootstrap(async_shard* s) {
    s->bootstrapping.store(false, std::memory_order_release);
    bool ready = false;
    if (!closed_.load(std::memory_order_acquire) &&
        !s->closed.load(std::memory_order_acquire)) {
      uv_async_t* h = new (std::nothrow) uv_async_t();
      if (h != nullptr) {
        uv_loop_t* l = reinterpret_cast<uv_loop_t*>(s->loop->get_handle());
        if (uv_async_init(l, h, wake_cb) == 0) {
          uv_unref(reinterpret_cast<uv_handle_t*>(h));
          h->data = s;
          s->wake = h;
          s->wake_ready.store(true, std::memory_order_release);
          mark_owner(s->loop, s);
          ready = true;
        } else {
          delete h;
        }
      }
    }
    if (!ready) {
      s->closed.store(true, std::memory_order_release);
      fail_shard_pending(s, uvcpp_db_status::MISUSE,
                         "池子已经关了（或建不出唤醒句柄），这条异步查询没跑");
      return;
    }
    drain_shard(s);
  }

  void on_wake(async_shard* s) {
    mark_owner(s->loop, s);
    reap_retired(s);
    drain_shard(s);
  }

  /// 在分片自己的循环线程上把排队的活发出去。
  void drain_shard(async_shard* s) {
    if (s->closed.load(std::memory_order_acquire) ||
        closed_.load(std::memory_order_acquire)) {
      return;
    }
    reap_retired(s);
    std::vector<pool_job_ptr> jobs = take_jobs(s);
    for (size_t i = 0; i < jobs.size(); ++i) {
      if (s->closed.load(std::memory_order_acquire) ||
          closed_.load(std::memory_order_acquire)) {
        for (size_t j = i; j < jobs.size(); ++j) {
          push_job(s, jobs[j]);
        }
        return;
      }
      uvcpp_db_client* c = nullptr;
      const uvcpp_db_status st = acquire_shard_conn(s, &c);
      if (st == uvcpp_db_status::NO_CONNECTION) {
        for (size_t j = i; j < jobs.size(); ++j) push_job(s, jobs[j]);
        return;
      }
      if (!uvcpp_db_ok(st)) {
        for (size_t j = i; j < jobs.size(); ++j) push_job(s, jobs[j]);
        std::string err;
        {
          std::lock_guard<std::mutex> lk(mu_);
          err = last_error_;
        }
        fail_shard_pending(s, uvcpp_db_status::OPEN_FAILED,
                           err.empty() ? std::string("开连接失败") : err);
        return;
      }
      s->in_flight.fetch_add(1, std::memory_order_relaxed);
      start_native(s, c, jobs[i]);
    }
  }

  /// 把一条活挂到 `c` 上。必须在分片的循环线程上（uv_poll_init 的规矩）。
  void start_native(async_shard* s, uvcpp_db_client* c,
                    const pool_job_ptr& job) {
    bool ok = false;
    if (job->kind == pool_job::K_QUERY_RAW) {
      ok = c->query_raw_async(
          s->loop, job->sql, job->params,
          [this, s, c, job](uvcpp_db_status st,
                            const uvcpp_db_raw_result& raw) {
            uvcpp_db_raw_result copy = raw;
            on_raw_async_done(s, c, job, st, std::move(copy));
          });
    } else {
      ok = c->query_async(
          s->loop, job->sql, job->params,
          [this, s, c, job](uvcpp_db_status st, uvcpp_db_table table) {
            on_async_done(s, c, job, st, std::move(table));
          });
    }
    if (ok) return;

    std::string err = c->last_error();
    if (err.empty()) err = "异步查询没投出去";
    s->in_flight.fetch_sub(1, std::memory_order_relaxed);
    retire_conn(s, c);
    job->status = uvcpp_db_status::NOT_CONNECTED;
    job->error = err;
    job->pool = nullptr;
    if (job->counters) job->counters->work_in_flight.fetch_sub(1);
    complete_pool_job(job, 0);
  }

  /// 一条异步查询落地。在本分片自己的循环线程上。
  void on_async_done(async_shard* s, uvcpp_db_client* c,
                     const pool_job_ptr& job, uvcpp_db_status st,
                     uvcpp_db_table table) {
    job->status = st;
    if (job->kind == pool_job::K_EXECUTE) {
      job->affected = table.affected_rows();
    }
    job->table = std::move(table);
    if (!uvcpp_db_ok(st)) {
      job->error = c->last_error();
      if (job->error.empty()) job->error = uvcpp_db_status_name(st);
    }

    s->in_flight.fetch_sub(1, std::memory_order_relaxed);
    if (st == uvcpp_db_status::NOT_CONNECTED ||
        closed_.load(std::memory_order_acquire)) {
      retire_conn(s, c);
    } else {
      s->free.push_back(c);
      async_free_count_.fetch_add(1, std::memory_order_relaxed);
    }
    reap_retired(s);
    drain_shard(s);

    job->pool = nullptr;
    if (job->counters) job->counters->work_in_flight.fetch_sub(1);
    complete_pool_job(job, 0);
  }

  /// 一条原始模式的异步查询落地。与 `on_async_done` 同一套收尾（归还连接、
  /// 记账、唤醒分片），只是产物换成 `uvcpp_db_raw_result`。
  void on_raw_async_done(async_shard* s, uvcpp_db_client* c,
                         const pool_job_ptr& job, uvcpp_db_status st,
                         uvcpp_db_raw_result raw) {
    job->status = st;
    job->raw = std::move(raw);
    if (!uvcpp_db_ok(st)) {
      job->error = c->last_error();
      if (job->error.empty()) job->error = uvcpp_db_status_name(st);
    }

    s->in_flight.fetch_sub(1, std::memory_order_relaxed);
    if (st == uvcpp_db_status::NOT_CONNECTED ||
        closed_.load(std::memory_order_acquire)) {
      retire_conn(s, c);
    } else {
      s->free.push_back(c);
      async_free_count_.fetch_add(1, std::memory_order_relaxed);
    }
    reap_retired(s);
    drain_shard(s);

    job->pool = nullptr;
    if (job->counters) job->counters->work_in_flight.fetch_sub(1);
    complete_pool_job(job, 0);
  }

  /// 投到真异步那条路。返回 0 或负的错误码（= 没投出去、回调不会来）。
  int submit_native(const pool_job_ptr& job, uvcpp_loop* loop) {
    if (loop == nullptr || closed_.load(std::memory_order_acquire)) {
      return UV_EINVAL;
    }
    job->pool = owner_;
    job->counters = counters_;
    job->alive = alive_;

    async_shard* s = shard_for_submit(loop);
    if (s == nullptr || s->closed.load(std::memory_order_acquire)) {
      return UV_EINVAL;
    }
    counters_->work_in_flight.fetch_add(1, std::memory_order_relaxed);
    if (!push_job(s, job)) {
      counters_->work_in_flight.fetch_sub(1, std::memory_order_relaxed);
      job->pool = nullptr;
      return UV_ENOMEM;
    }

    if (is_owner(loop)) {
      drain_shard(s);
    } else {
      wake_shard(s);
    }
    return 0;
  }

  /// 从别的线程投过来：叫醒那条循环。唤醒句柄还没建就先建（必须在循环
  /// 线程上，所以借一次 uv_queue_work —— 每条循环只付这一次）。
  void wake_shard(async_shard* s) {
    if (s->wake_ready.load(std::memory_order_acquire)) {
      uv_async_send(s->wake);
      return;
    }
    bool expected = false;
    if (!s->bootstrapping.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
      return;  // 已经有人在建了，它建好会 drain
    }
    boot_req* b = new (std::nothrow) boot_req();
    if (b == nullptr) {
      s->bootstrapping.store(false, std::memory_order_release);
      fail_shard_pending(s, uvcpp_db_status::MISUSE, "分配唤醒请求失败");
      return;
    }
    b->pool = this;
    b->shard = s;
    b->req.data = b;
    uv_loop_t* l = reinterpret_cast<uv_loop_t*>(s->loop->get_handle());
    if (uv_queue_work(l, &b->req, boot_work, boot_after) != 0) {
      delete b;
      s->bootstrapping.store(false, std::memory_order_release);
      fail_shard_pending(s, uvcpp_db_status::MISUSE,
                         "把唤醒请求投到循环上失败");
    }
  }

  /// 这个 URL 的后端能不能真异步（造一个一次性驱动问一声，不开连接）。
  static bool url_supports_native_async(const std::string& url) {
    db_detail::uvcpp_db_url parsed;
    std::string err;
    if (!uvcpp_db_ok(db_detail::uvcpp_db_url::parse(url, &parsed, &err))) return false;
    std::unique_ptr<db_detail::uvcpp_db_driver> d =
        db_detail::uvcpp_db_make_driver(parsed.scheme);
    return d && d->async_query_supported();
  }
};

// ---------------------------------------------------------------------------
// uvcpp_db_pool
// ---------------------------------------------------------------------------

uvcpp_db_pool::uvcpp_db_pool() : impl_(new impl()) { impl_->owner_ = this; }

uvcpp_db_pool::~uvcpp_db_pool() {
  // **顺序承重：这句必须在 `impl_` 这个成员被销毁之前跑。**
  //
  // 在途的活（池线程上的 `run_pool_job`）会经**公开对象指针**回头调
  // `p->acquire()` / `p->release()` —— 那都是 `impl_->…`。而 `impl_` 是个
  // `std::unique_ptr`，两个标准库的析构顺序**正好相反**：
  //
  //   libstdc++（Linux）：先 `get_deleter()(ptr)`（跑 `~impl`），**之后**才置空；
  //   libc++（macOS）   ：`~unique_ptr(){ reset(); }`，而 `reset()` 是
  //                       **先把成员指针置成 nullptr，再调 deleter**。
  //
  // 于是只要那段「等 work 相归零」留在 `~impl()` 里，macOS 上等的就是
  // 「`impl_` 已经空了」的那扇窗：工作线程撞在 `impl_->mu_` 上直接 SEGV。
  // 现场指纹是**出错地址 `0x18`**（`mu_` 在 `impl` 里偏移 8，glibc 的
  // `pthread_mutex_lock` 头一件事是读 `pthread_mutex_t::__kind`，那又在
  // 互斥量内偏移 16 —— 8 + 16 = 0x18），栈顶是
  // `pthread_mutex_lock` ← `uvcpp_db_pool::acquire()` ← `callback_work`。
  // Linux 上永远看不见 —— libstdc++ 恰好把指针留到 deleter 返回之后；MSVC 也
  // 不置空。
  //
  // **这个 bug 在本机（Linux）也能验，办法是把 libc++ 的时序搬过来**：把
  // `uvcpp_db_pool::~uvcpp_db_pool` 临时代码写成
  // `impl* raw = impl_.release(); delete raw;`（等价于 libc++ 的"先置空再跑
  // deleter"），出事那版会在第 4 节那条用例上稳定 SEGV 在 0x18；把 drain 提到
  // 析构体里（就是现在这样）则 5/5 绿。改这种顺序时值得照这个法子先复现一遍。
  //
  // 放到析构体里（成员析构**之前**）就够：`wind_down()` 返回时 work 相已经归零，
  // 此后没有任何工作线程还会碰这个对象，`impl_` 怎么销毁都安全。
  impl_->wind_down();
}

uvcpp_db_status uvcpp_db_pool::init(const std::string& url, size_t min, size_t max) {
  if (max == 0) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = "max 不能是 0";
    return uvcpp_db_status::MISUSE;
  }
  if (min > max) min = max;

  close();  // 再 init 就是重来一遍

  {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->url_ = url;
    impl_->min_ = min;
    impl_->max_.store(max, std::memory_order_release);
    impl_->closed_.store(false, std::memory_order_release);
    impl_->last_error_.clear();
    impl_->created_total_.store(0, std::memory_order_relaxed);
    impl_->reused_total_.store(0, std::memory_order_relaxed);
    // 后端能不能真异步，问一次（造个一次性驱动，不开连接）。不能就一直走
    // 线程池那条老路。
    impl_->async_capable_.store(impl::url_supports_native_async(url));
  }

  // min 条**立刻**开：连不上就在这里报出来，不留到第一次查询 —— `open` 一次
  // 1.9~2.4 ms，摊到第一次查询上只是把那个延迟藏起来，不是消掉。
  for (size_t i = 0; i < min; ++i) {
    std::unique_lock<std::mutex> lk(impl_->mu_);
    const uvcpp_db_status st = impl_->open_into_locked(lk);
    if (!uvcpp_db_ok(st)) {
      // 起不来就退回"空的、没 init"：修好问题可以再 init 一次（此时池子是空的，
      // 不会留下半开的连接）。
      impl_->closed_.store(true, std::memory_order_release);
      return st;
    }
    impl_->put_back_locked(impl_->owned_.back().get(), false);
  }
  return uvcpp_db_status::OK;
}

void uvcpp_db_pool::close() {
  {
    std::unique_lock<std::mutex> lk(impl_->mu_);
    impl_->closed_.store(true, std::memory_order_release);
    impl_->url_.clear();
    // 空闲的连接全部释放；**在借的一个都不动** —— 调用方手上还捏着那个指针，池子
    // 不能在它不知情的时候把连接抽掉。在借的仍然归池子所有，`release()` 或析构时
    // 才释放（见头里那条"析构前请确认 in_use() == 0"）。
    for (const impl::idle_entry& e : impl_->idle_) {
      impl_->erase_owned_locked(e.c);
    }
    impl_->idle_.clear();
    impl_->async_capable_.store(false);
  }
  impl_->cv_.notify_all();
  // 排队的异步活不可能再跑了：一条一条按失败交付（在锁外，回调可能做任何事）。
  std::vector<impl::async_shard*> shards;
  {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    for (auto& kv : impl_->shards_) shards.push_back(kv.second.get());
  }
  for (size_t i = 0; i < shards.size(); ++i) {
    shards[i]->closed.store(true, std::memory_order_release);
    if (shards[i]->pending_count.load(std::memory_order_acquire) != 0) {
      impl_->fail_shard_pending(shards[i], uvcpp_db_status::MISUSE,
                                "池子已经关了（异步查询没跑）");
    }
  }
}

uvcpp_db_client* uvcpp_db_pool::acquire() {
  std::unique_lock<std::mutex> lk(impl_->mu_);
  return impl_->acquire_locked(lk, impl_->acquire_timeout_ms_);
}

uvcpp_db_client* uvcpp_db_pool::acquire(int timeout_ms) {
  std::unique_lock<std::mutex> lk(impl_->mu_);
  return impl_->acquire_locked(lk, timeout_ms);
}

void uvcpp_db_pool::release(uvcpp_db_client* client) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->put_back_locked(client, false);
}

void uvcpp_db_pool::discard(uvcpp_db_client* client) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->put_back_locked(client, true);
}

// ---- 代借代还 ----
//
// 每一条都是同一个形状：借 → 干 → （死了就 discard，否则 release）→ 失败时把
// 连接给的错误文案记到池子的 `last_error_` 上。`NOT_CONNECTED` 一律不还回池子。

uvcpp_db_status uvcpp_db_pool::query(const std::string& sql, uvcpp_db_table* out) {
  return query(sql, uvcpp_db_params(), out);
}

uvcpp_db_status uvcpp_db_pool::query(const std::string& sql,
                                     const uvcpp_db_params& params,
                                     uvcpp_db_table* out) {
  if (out == nullptr) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = "结果集指针是空的";
    return uvcpp_db_status::MISUSE;
  }
  uvcpp_db_client* c = nullptr;
  const uvcpp_db_status acq = impl_->acquire_guarded(&c);
  if (c == nullptr) return acq;
  const uvcpp_db_status st = c->query(sql, params, out);
  const std::string err = c->last_error();
  if (st == uvcpp_db_status::NOT_CONNECTED) {
    discard(c);
  } else {
    release(c);
  }
  if (!uvcpp_db_ok(st)) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = err;
  }
  return st;
}

uvcpp_db_status uvcpp_db_pool::query_raw(const std::string& sql,
                                         const uvcpp_db_params& params,
                                         uvcpp_db_raw_result* out,
                                         std::string* err) {
  if (out == nullptr) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = "原始结果指针是空的";
    if (err) *err = impl_->last_error_;
    return uvcpp_db_status::MISUSE;
  }
  *out = db_detail::raw_empty_result();
  uvcpp_db_client* c = nullptr;
  const uvcpp_db_status acq = impl_->acquire_guarded(&c);
  if (c == nullptr) {
    if (err) *err = last_error();
    return acq;
  }
  std::string local_err;
  const uvcpp_db_status st = c->query_raw(sql, params, out, &local_err);
  const std::string c_err = c->last_error();
  if (st == uvcpp_db_status::NOT_CONNECTED) {
    discard(c);
  } else {
    release(c);
  }
  if (!uvcpp_db_ok(st)) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = local_err.empty() ? c_err : local_err;
  }
  if (err) *err = local_err;
  return st;
}

uvcpp_db_status uvcpp_db_pool::execute(const std::string& sql,
                                       const uvcpp_db_params& params,
                                       int64_t* affected) {
  uvcpp_db_client* c = nullptr;
  const uvcpp_db_status acq = impl_->acquire_guarded(&c);
  if (c == nullptr) return acq;
  const uvcpp_db_status st = c->execute(sql, params, affected);
  const std::string err = c->last_error();
  if (st == uvcpp_db_status::NOT_CONNECTED) {
    discard(c);
  } else {
    release(c);
  }
  if (!uvcpp_db_ok(st)) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = err;
  }
  return st;
}

uvcpp_db_status uvcpp_db_pool::insert(const std::string& sql,
                                      const uvcpp_db_params& params,
                                      uvcpp_db_value* new_id) {
  uvcpp_db_client* c = nullptr;
  const uvcpp_db_status acq = impl_->acquire_guarded(&c);
  if (c == nullptr) return acq;
  const uvcpp_db_status st = c->insert(sql, params, new_id);
  const std::string err = c->last_error();
  if (st == uvcpp_db_status::NOT_CONNECTED) {
    discard(c);
  } else {
    release(c);
  }
  if (!uvcpp_db_ok(st)) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = err;
  }
  return st;
}

uvcpp_db_status uvcpp_db_pool::ping() {
  uvcpp_db_client* c = nullptr;
  const uvcpp_db_status acq = impl_->acquire_guarded(&c);
  if (c == nullptr) return acq;
  const uvcpp_db_status st = c->ping();
  const std::string err = c->last_error();
  if (st == uvcpp_db_status::NOT_CONNECTED) {
    discard(c);
  } else {
    release(c);
  }
  if (!uvcpp_db_ok(st)) {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    impl_->last_error_ = err;
  }
  return st;
}

// ---- 异步 ----

namespace {

pool_job_ptr make_pool_job(pool_job::kind_t kind, const std::string& sql,
                           const uvcpp_db_params& params) {
  pool_job_ptr job(new pool_job());
  job->kind = kind;
  job->sql = sql;
  job->params = params;
  return job;
}

}  // namespace

int uvcpp_db_pool::query(uvcpp_loop* loop, const std::string& sql, const table_cb& cb) {
  return query(loop, sql, uvcpp_db_params(), cb);
}

int uvcpp_db_pool::query(uvcpp_loop* loop, const std::string& sql,
                         const uvcpp_db_params& params, const table_cb& cb) {
  pool_job_ptr job = make_pool_job(pool_job::K_QUERY, sql, params);
  job->table_cb_fn = cb;  // **先填回调再投递**：投出去之后那条线程随时可能跑完
  return impl_->submit_job(job, loop);
}

int uvcpp_db_pool::query_raw(uvcpp_loop* loop, const std::string& sql,
                             const uvcpp_db_params& params,
                             const raw_cb& cb) {
  pool_job_ptr job = make_pool_job(pool_job::K_QUERY_RAW, sql, params);
  job->raw_cb_fn = cb;
  return impl_->submit_job(job, loop);
}

int uvcpp_db_pool::execute(uvcpp_loop* loop, const std::string& sql,
                           const uvcpp_db_params& params, const exec_cb& cb) {
  pool_job_ptr job = make_pool_job(pool_job::K_EXECUTE, sql, params);
  job->exec_cb_fn = cb;
  return impl_->submit_job(job, loop);
}

int uvcpp_db_pool::insert(uvcpp_loop* loop, const std::string& sql,
                          const uvcpp_db_params& params, const exec_cb& cb) {
  pool_job_ptr job = make_pool_job(pool_job::K_INSERT, sql, params);
  job->exec_cb_fn = cb;
  return impl_->submit_job(job, loop);
}

int uvcpp_db_pool::transaction(uvcpp_loop* loop, const tx_body& body,
                               const tx_cb& cb,
                               const uvcpp_db_tx_options& opts) {
  if (loop == nullptr || !body) return UV_EINVAL;
  pool_job_ptr job(new pool_job());
  job->kind       = pool_job::K_TRANSACTION;
  job->tx_body_fn = body;
  // **先填回调再投递**：投出去之后那条线程随时可能跑完（与上面几条同理）。
  job->tx_cb_fn = cb;
  job->tx_opts  = opts;
  return impl_->submit_job(job, loop);
}

uvcpp_db_tx_stats uvcpp_db_pool::tx_stats() const {
  uvcpp_db_tx_stats out;
  std::shared_ptr<pool_counters> c;
  {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    c = impl_->counters_;
  }
  if (!c) return out;
  out.total               = c->tx_total.load();
  out.committed           = c->tx_committed.load();
  out.rolled_back         = c->tx_rolled_back.load();
  out.failed              = c->tx_failed.load();
  out.timed_out           = c->tx_timed_out.load();
  out.acquire_timeouts    = c->tx_acquire_timeouts.load();
  out.total_us            = c->tx_total_us.load();
  out.max_us              = c->tx_max_us.load();
  return out;
}

// ---- 调参与观测 ----

void uvcpp_db_pool::set_acquire_timeout_ms(int ms) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->acquire_timeout_ms_ = ms < 0 ? 0 : ms;
}

void uvcpp_db_pool::set_idle_timeout_ms(int ms) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->idle_timeout_ms_ = ms < 0 ? 0 : ms;
}

void uvcpp_db_pool::set_check_on_acquire(bool on) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->check_on_acquire_ = on;
}

void uvcpp_db_pool::set_timeout_ms(int ms) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->client_timeout_ms_ = ms < 0 ? 0 : ms;
}

size_t uvcpp_db_pool::size() const {
  return impl_->owned_count_.load(std::memory_order_acquire);
}

size_t uvcpp_db_pool::in_use() const {
  const size_t total = impl_->owned_count_.load(std::memory_order_acquire);
  size_t idle = 0;
  {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    idle = impl_->idle_.size();
  }
  idle += impl_->async_free_count_.load(std::memory_order_acquire);
  return total > idle ? total - idle : 0;
}

size_t uvcpp_db_pool::idle() const {
  size_t idle = 0;
  {
    std::lock_guard<std::mutex> lk(impl_->mu_);
    idle = impl_->idle_.size();
  }
  return idle + impl_->async_free_count_.load(std::memory_order_acquire);
}

size_t uvcpp_db_pool::max_size() const {
  return impl_->max_.load(std::memory_order_acquire);
}

size_t uvcpp_db_pool::min_size() const {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  return impl_->min_;
}

uint64_t uvcpp_db_pool::created_total() const {
  return impl_->created_total_.load(std::memory_order_relaxed);
}

uint64_t uvcpp_db_pool::reused_total() const {
  return impl_->reused_total_.load(std::memory_order_relaxed);
}

std::string uvcpp_db_pool::last_error() const {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  return impl_->last_error_;
}

size_t uvcpp_db_pool::close_idle() {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  return impl_->prune_idle_locked(true);
}

void uvcpp_db_pool::set_native_async(bool on) {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  impl_->native_async_ = on;
}

bool uvcpp_db_pool::native_async() const {
  std::lock_guard<std::mutex> lk(impl_->mu_);
  return impl_->native_async_;
}

bool uvcpp_db_pool::detach_loop(uvcpp_loop* loop) {
  if (loop == nullptr) return false;
  std::unique_lock<std::mutex> lk(impl_->mu_);
  auto it = impl_->shards_.find(loop);
  if (it == impl_->shards_.end()) return true;
  impl::async_shard* s = it->second.get();
  if (s->in_flight.load(std::memory_order_acquire) != 0 ||
      s->pending_count.load(std::memory_order_acquire) != 0 ||
      s->bootstrapping.load(std::memory_order_acquire)) {
    impl_->last_error_ =
        "这条循环上还有在飞/排队的异步查询，detach_loop 什么都不做（等它们落地再来）";
    return false;
  }
  s->closed.store(true, std::memory_order_release);
  impl_->forget_owner(loop);
  // 分片连接与循环绑定；detach 是显式的收尾路径，直接关掉并把名额还回去。
  // 热路径不经过这里，所以可以接受一次同步 PQfinish。
  for (size_t i = 0; i < s->owned.size(); ++i) {
    s->owned[i]->close();
    impl_->release_slot();
  }
  s->owned.clear();
  impl_->async_free_count_.fetch_sub(s->free.size(), std::memory_order_relaxed);
  s->free.clear();
  s->retired.clear();
  // 唤醒句柄：uv_close 之后 libuv 还要碰它，直到关闭回调跑完；句柄是堆上
  // 单独一块，由关闭回调 delete（分片对象此刻就可以死）。
  if (s->wake_ready.load(std::memory_order_acquire)) {
    uv_close(reinterpret_cast<uv_handle_t*>(s->wake), impl::wake_close_cb);
    s->wake = nullptr;
    s->wake_ready.store(false, std::memory_order_release);
  }
  impl_->shards_.erase(it);
  lk.unlock();
  impl_->cv_.notify_all();
  return true;
}
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
