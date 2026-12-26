/**
 * @file xt_runtime.c
 * @brief 玄铁编程语言 (XuanTie) 运行时环境实现核心
 * 
 * 本文件是玄铁语言的底层支柱，负责处理内存分配、对象生命周期管理（ARC）、
 * 核心数据结构（数组、字典、字符串）以及与操作系统的交互（文件 I/O、系统执行等）。
 * 
 * 设计核心原则：
 * 1. 标记指针 (Tagged Pointer)：利用 64 位指针的最低位 (LSB) 区分整数和对象指针。
 * 2. 自动引用计数 (ARC)：通过对象头部的原子计数器实现自动内存管理。
 * 3. 区域分配 (Arena)：为高性能自举编译提供批量内存分配和一次性回收能力。
 * 4. 跨 ABI 兼容性：专门针对 MinGW 工具链优化了变参 FFI 调用。
 */

// xt_net.c 提供的函数（避免循环依赖，不在头文件中声明）

#define __USE_MINGW_ANSI_STDIO 1 // 强制 MinGW 使用兼容 C99 的 stdio 实现，支持 %lld 和 UTF-8
#include "xt_runtime.h"
#include "xt_threadpool.h"
#include "xt_net.h"
#include <inttypes.h>
#include <time.h>
#include <locale.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <math.h>
#include <errno.h>
#include <stdarg.h>

// 定义在文件后部(字符串转换段);小数数组的 join 分支先用,故前置声明
XTString* xt_float_to_string(double val);

#ifdef _WIN32
#include <shellapi.h>
#include <io.h>
#include <fcntl.h>
#include <direct.h>  // _wmkdir/_wrmdir/_wchdir(批次一文件系统扩充)
#else
#include <unistd.h>  // readlink / usleep（非 Windows 必需）
#include <sys/wait.h>  // WIFEXITED/WEXITSTATUS（POSIX 子进程退出码归一化,issue #30）
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>   // xt_self_path 的 macOS 分支用 _NSGetExecutablePath
#endif

// --- 前置内部函数声明 ---
// issue #126:字符串取字(定义在 826 行)用到负索引诊断,而该函数定义在 1300+ 行,先声明。
void xt_index_negative(int64_t index);
// issue #113:硬错误 handler 在活动尝试块内要转为可捕异常(异常机制定义在本文件 1690 行附近),先声明。
int xt_exc_active(void);
void xt_exc_raise(const char* msg);
static void print_pool_stats();
static int xt_is_real_ptr(XTValue val);
static const char* xt_type_label_zh(XTValue v);   // URL/字节内置的报错文案要用(定义在文件后部)

/**
 * @struct XTArena
 * @brief 区域分配器结构体
 * 
 * 用于自举编译器等高性能场景。Arena 是一块连续的预分配内存。
 * 在 Arena 中分配的对象引用计数被设为“长生不老”(IMMORTAL)，
 * 这样在编译期间无需频繁触发 ARC 释放，最后统一销毁 Arena 即可。
 */
typedef struct XTArena {
    XTObject header;    ///< 对象头，用于兼容 ARC 检查
    char* buffer;       ///< 内存块起始地址
    size_t size;        ///< 块总大小
    size_t offset;      ///< 当前分配偏移量
    struct XTArena* next; ///< 链表指针，用于支持 Arena 自动扩容
} XTArena;

// 全局状态
XTArena* g_current_arena = NULL; ///< 当前活动的内存区域（供 xt_net.c accept 线程访问）
static int g_arena_stat_enabled_flag = 0; ///< 诊断开关快路径(避免每次字面量调用统计函数)

#ifdef _WIN32
static __declspec(thread) XTArena* g_thread_arena = NULL; // TLS: 每线程独立 Arena
#else
static __thread XTArena* g_thread_arena = NULL;
#endif

static XTValue g_xt_args = XT_NULL;      ///< 命令行参数缓存
static XTWeakSlot* g_weak_slots = NULL;   ///< 弱引用旁路链表头部
static xt_chan_mutex_t g_weak_mutex;      ///< 保护 g_weak_slots 的锁

// 主线程标识:xt_init 记录。主线程在通道上无限阻塞时需泵用户态调度器,
// 否则主线程睡死会把 fiber 世界一起饿死(实测死锁)。
#if defined(_WIN32)
static DWORD g_main_thread_id = 0;
#define XT_THREAD_SELF() GetCurrentThreadId()
#define XT_THREAD_EQ(a,b) ((a)==(b))
#else
static pthread_t g_main_thread_id;
static int g_main_thread_id_set = 0;
#define XT_THREAD_SELF() pthread_self()
#define XT_THREAD_EQ(a,b) pthread_equal((a),(b))
#endif

// 弱引用全局锁操作（用于 xt_weak_init / xt_dict_weak_init / xt_weak_clear）
#define WEAK_LOCK()   XT_CHAN_MUTEX_LOCK(&g_weak_mutex)
#define WEAK_UNLOCK() XT_CHAN_MUTEX_UNLOCK(&g_weak_mutex)

// 函数原型声明
XTArena* xt_arena_new_raw(size_t size);
XTArena* xt_arena_new(XTValue size_val);
XTValue xt_arena_capacity(XTArena* arena);
static void arena_stat_note_string(const char* data, size_t len, int from_concat,
                                   int empty_left, int empty_right);
static void arena_stat_note_literal(int kind);
void* xt_arena_alloc_raw(size_t size);
void* xt_arena_alloc(size_t size, uint32_t type_id);
static uint64_t xt_hash_value(XTValue val);
static void xt_dict_grow(XTDict* dict);
static void dict_snap_record(XTDict* dict, XTValue key, int had, XTValue old_value);
static XTDictEntry* dict_entry_alloc(XTDict* dict);
static void dict_entry_free(XTDict* dict, XTDictEntry* entry);
static XTDictEntry** dict_buckets_alloc(XTDict* dict, size_t cap);
static void dict_buckets_free(XTDict* dict, XTDictEntry** buckets);

/**
 * @brief 初始化运行时环境
 * 
 * 在程序启动时由 main 函数调用。
 * 关键点：
 * 1. 设置 Windows 控制台为 UTF-8 编码 (CP 65001)，解决中文显示问题。
 * 2. 设置区域设置 (Locale) 为 UTF8，确保 MinGW 的 printf/fprintf 能正确处理多字节字符。
 */
// ============================================================
// 用户态调度器 (P5)
// ============================================================
XTScheduler* g_scheduler = NULL;

#if defined(_WIN32)
static int64_t _sched_now_us() {
    static LARGE_INTEGER _freq = {0};
    if (_freq.QuadPart == 0) { QueryPerformanceFrequency(&_freq); }
    LARGE_INTEGER _now; QueryPerformanceCounter(&_now);
    return (int64_t)((_now.QuadPart * 1000000) / _freq.QuadPart);
}
// 高分辨率等待:普通 CreateWaitableTimer 受系统时钟粒度(默认15.6ms)限制,
// 实测调度器空闲等待被放大到 ~15ms/次。HIGH_RESOLUTION 将其压到亚毫秒(需 Win10 1803+,失败则回退)。
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002  // TDM-GCC 头文件过旧未定义此标志
#endif
#define _sched_sleep_us(us) do { if (us > 0) { \
    HANDLE _t = CreateWaitableTimerEx(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS); \
    if (!_t) { _t = CreateWaitableTimer(NULL, TRUE, NULL); } \
    LARGE_INTEGER _due; _due.QuadPart = -(LONGLONG)(us * 10); \
    SetWaitableTimer(_t, &_due, 0, NULL, NULL, FALSE); WaitForSingleObject(_t, INFINITE); CloseHandle(_t); } } while(0)
#else
static int64_t _sched_now_us() {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
#define _sched_sleep_us(us) do { if (us > 0) { struct timespec _ts = {0, (long)(us * 1000)}; nanosleep(&_ts, NULL); } } while(0)
#endif

static void _sched_timer_up(XTFiber** heap, int idx) {
    while (idx > 0) { int p = (idx-1)/2; if (heap[idx]->wakeup_at >= heap[p]->wakeup_at) break;
        XTFiber* t = heap[idx]; heap[idx] = heap[p]; heap[p] = t; idx = p; }
}
static void _sched_timer_down(XTFiber** heap, int count, int idx) {
    for (;;) { int l=idx*2+1, r=idx*2+2, s=idx;
        if (l<count && heap[l]->wakeup_at < heap[s]->wakeup_at) s=l;
        if (r<count && heap[r]->wakeup_at < heap[s]->wakeup_at) s=r;
        if (s==idx) break; XTFiber* t=heap[idx]; heap[idx]=heap[s]; heap[s]=t; idx=s; }
}

// 调度器全局锁：worker 线程(xt_async_notify_complete→wake_task)与调度器线程并发访问
// fiber 状态数组/就绪队列/定时器堆，所有对外操作逐一加锁保证原子性。
static xt_chan_mutex_t g_sched_mutex;
static int g_sched_mutex_inited = 0;
#define SCHED_LOCK()   do { if (g_sched_mutex_inited) XT_CHAN_MUTEX_LOCK(&g_sched_mutex); } while(0)
#define SCHED_UNLOCK() do { if (g_sched_mutex_inited) XT_CHAN_MUTEX_UNLOCK(&g_sched_mutex); } while(0)

// 唤醒事件:worker 完成任务时 SetEvent,调度器空闲等待从「固定睡 1ms」改为「事件驱动」,
// 消除嵌套等待的 ~1ms 轮询延迟(实测 1080µs/跳,其中绝大部分是这个固定睡眠)
#if defined(_WIN32)
static HANDLE g_sched_wake_event = NULL;
#endif

// drain 线程池只在主线程的顶层 scheduler_run 生效:worker 线程内(xt_async_wait 驱动 fiber 时)
// 若也 drain,会因「在途任务含 worker 自己」自死锁(实测 67/73/74 单元挂死 250s 超时)。
// 复用 xt_init 已记录的主线程标识(g_main_thread_id,通道泵送同款,记录先于 xt_scheduler_init)。
#if defined(_WIN32)
#define SCHED_IS_MAIN_THREAD() (g_main_thread_id != 0 && XT_THREAD_EQ(XT_THREAD_SELF(), g_main_thread_id))
#else
#define SCHED_IS_MAIN_THREAD() (g_main_thread_id_set && XT_THREAD_EQ(XT_THREAD_SELF(), g_main_thread_id))
#endif

// issue #142:主线程泵送不得被「永不结束的后台任务」永久卡住。
// 主脚本到底后,main 末尾会调用 xt_scheduler_run() 排空线程池——有限任务必须执行完
// (issue #31 / Test/99_异步裸spawn退出 锁定的语义);但异步块可以是常驻心跳/服务循环,
// 线程池 busy_count 永远 > 0,旧实现「全静止才返回」会永不返回,进程退不出、主线程的
// 通道操作也一起卡死。现改为**有界等待**:预算耗尽即放弃等待直接返回(不杀后台任务,
// 进程退出时由 OS 回收),有限任务的完整 drain 语义保持不变。
// 预算默认 2000ms,可用环境变量 XT_SCHED_DRAIN_MS 覆盖(毫秒;0=不等待;非法值回退默认)。
#define XT_SCHED_DRAIN_DEFAULT_MS 2000
static int64_t _sched_drain_budget_us(void) {
    static int _inited = 0;
    static int64_t _us = (int64_t)XT_SCHED_DRAIN_DEFAULT_MS * 1000;
    if (!_inited) {
        _inited = 1;
        const char* env = getenv("XT_SCHED_DRAIN_MS");
        if (env && *env) {
            char* end = NULL;
            long ms = strtol(env, &end, 10);
            if (end && *end == '\0' && ms >= 0) { _us = (int64_t)ms * 1000; }
        }
    }
    return _us;
}

// fiber 槽位回收:空闲栈(存 fiber 下标)。槽位在「完成且结果已消费」后入栈,spawn 优先复用,
// 防止长线程序把池打满(原模型:槽位永不复用,累积超上限即显式报错退出)
static int* g_fiber_free_ids = NULL;
static int  g_fiber_free_top = 0;

// 回收已完成且结果已消费的 fiber 槽位:释放状态结构体与结果引用
static void _xt_fiber_recycle(int fid) {
    if (!g_scheduler || fid < 0 || fid >= g_scheduler->fiber_count) return;
    XTFiber* f = &g_scheduler->fibers[fid];
    if (f->status != XT_FIBER_DONE || !f->result_consumed || f->in_free_list) return;
    if (f->state) { free(f->state); f->state = NULL; }
    if (f->result) { xt_release(f->result); f->result = 0; }
    f->in_free_list = 1;
    SCHED_LOCK();
    g_fiber_free_ids[g_fiber_free_top++] = fid;
    SCHED_UNLOCK();
}

// 无锁版入队：仅供已持有锁的内部路径使用
static void _sched_enqueue_nolock(XTFiber* f) {
    f->next = NULL;
    if (g_scheduler->ready_tail) { g_scheduler->ready_tail->next = f; }
    else { g_scheduler->ready_head = f; }
    g_scheduler->ready_tail = f;
}

void xt_scheduler_timer_add(XTFiber* f, int64_t wakeup_at) {
    SCHED_LOCK();
    if (g_scheduler->timer_count >= XT_TIMER_HEAP_SIZE) {
        SCHED_UNLOCK();
        fprintf(stderr, "[玄铁运行时错误] 定时器堆溢出(超过 %d 个并发睡眠),fiber 无法注册睡眠\n", XT_TIMER_HEAP_SIZE);
        exit(1);
    }
    f->wakeup_at = wakeup_at; f->status = XT_FIBER_SLEEPING;
    int idx = g_scheduler->timer_count++;
    g_scheduler->timer_heap[idx] = f;
    _sched_timer_up(g_scheduler->timer_heap, idx);
    SCHED_UNLOCK();
}
void xt_scheduler_timer_tick(int64_t now) {
    SCHED_LOCK();
    while (g_scheduler->timer_count > 0) {
        XTFiber* f = g_scheduler->timer_heap[0];
        if (f->wakeup_at > now) break;
        g_scheduler->timer_heap[0] = g_scheduler->timer_heap[--g_scheduler->timer_count];
        if (g_scheduler->timer_count > 0) _sched_timer_down(g_scheduler->timer_heap, g_scheduler->timer_count, 0);
        f->status = XT_FIBER_READY; _sched_enqueue_nolock(f);
    }
    SCHED_UNLOCK();
}
void xt_scheduler_enqueue(XTFiber* f) {
    SCHED_LOCK();
    _sched_enqueue_nolock(f);
    SCHED_UNLOCK();
}
XTFiber* xt_scheduler_dequeue() {
    SCHED_LOCK();
    XTFiber* f = g_scheduler->ready_head;
    if (f) { g_scheduler->ready_head = f->next; if (!g_scheduler->ready_head) g_scheduler->ready_tail = NULL; f->next = NULL; }
    SCHED_UNLOCK();
    return f;
}
void xt_scheduler_init() {
    g_scheduler = (XTScheduler*)calloc(1, sizeof(XTScheduler));
    g_scheduler->fibers = (XTFiber*)calloc(XT_MAX_FIBERS, sizeof(XTFiber));
    g_fiber_free_ids = (int*)malloc(sizeof(int) * XT_MAX_FIBERS);
    g_fiber_free_top = 0;
    if (!g_sched_mutex_inited) { XT_CHAN_MUTEX_INIT(&g_sched_mutex); g_sched_mutex_inited = 1; }
#if defined(_WIN32)
    if (!g_sched_wake_event) { g_sched_wake_event = CreateEvent(NULL, FALSE, FALSE, NULL); } // 自动重置
#endif
}
XTFiber* xt_scheduler_spawn(void* state, int (*poll)(void*)) {
    if (!g_scheduler) xt_scheduler_init();   // 懒初始化:不创建 fiber 的程序不再预占 65535×XTFiber
    if (!g_scheduler) return NULL;
    SCHED_LOCK();
    XTFiber* f = NULL;
    if (g_fiber_free_top > 0) {
        // 优先复用「已完成且结果已消费」的槽位,防止池被长线程序打满
        int idx = g_fiber_free_ids[--g_fiber_free_top];
        f = &g_scheduler->fibers[idx];
    } else {
        if (g_scheduler->fiber_count >= XT_MAX_FIBERS) { SCHED_UNLOCK(); return NULL; }
        f = &g_scheduler->fibers[g_scheduler->fiber_count++];
    }
    f->state = state; f->poll = poll; f->status = XT_FIBER_READY;
    f->wait_target = NULL; f->result = 0; f->next = NULL; f->wakeup_at = 0;
    f->result_consumed = 0; f->in_free_list = 0;
    _sched_enqueue_nolock(f);
    SCHED_UNLOCK();
    return f;
}

XTValue xt_fiber_spawn(void* state, int (*poll)(void*)) {
    XTFiber* f = xt_scheduler_spawn(state, poll);
    if (!f) {
        // 宁可显式报错也不返回 -1 让 等待 侧解引用野指针(实测 Segfault)
        fprintf(stderr, "[玄铁运行时错误] fiber 池耗尽(超过 %d 个),无法创建新 fiber\n", XT_MAX_FIBERS);
        exit(1);
    }
    // 句柄 = 槽位下标 + 1:让 0(空)成为明确的非法句柄。
    // 否则 fiber 0 的句柄与 空 同值,等待/try_wait/prologue 的空槽判定会把 fiber 0 误判为空(实测竞态)
    return (XTValue)(uintptr_t)(f - g_scheduler->fibers) + 1;
}

// 内部泵送实现:drain_budget_us = 主线程等待线程池静止的预算(0=不等待,负值按 0)。
// 拆出预算参数供内部有界调用(如 选 的泵送按剩余超时截断),公开 ABI 仍是 xt_scheduler_run()。
static void _sched_run_budget(int64_t drain_budget_us) {
    if (!g_scheduler) return;
    if (drain_budget_us < 0) drain_budget_us = 0;
    int64_t drain_deadline = 0;   // 0=尚未进入等待线程池的窗口;懒设为 now+budget
    // 纯线程池任务场景(fiber_count==0,如裸 spawn 异步块后直接走到 main 末尾):
    // 主线程须 drain 排队+执行中的任务,否则 return 后 main 退出会把 worker 上的任务杀掉(失语竞态)。
    // 仅主线程 drain:worker 内(xt_async_wait 驱动)若也等 busy,在途任务含 worker 自己→自死锁。
    // 自旋期间若有 fiber 被任务内嵌套 spawn,则转出主循环驱动之。
    // issue #142:等待线程池静止改为有界,预算耗尽即返回(后台常驻任务不杀,进程退出清理)。
    if (g_scheduler->fiber_count == 0) {
        if (!SCHED_IS_MAIN_THREAD()) return;
        drain_deadline = _sched_now_us() + drain_budget_us;
        while (xt_threadpool_busy_count() > 0) {
            if (g_scheduler->fiber_count > 0) break;
            if (_sched_now_us() >= drain_deadline) break;
            _sched_sleep_us(1000);
        }
        if (g_scheduler->fiber_count == 0) return;
    }
    // 重入防护:worker 线程(线程池任务内 等待 fiber)可能与主线程同时到达,
    // 双重驱动会破坏就绪队列。后到者直接返回,由 xt_async_wait 侧自旋等待目标完成。
    SCHED_LOCK();
    if (g_scheduler->running) { SCHED_UNLOCK(); return; }
    g_scheduler->running = 1;
    SCHED_UNLOCK();
    while (g_scheduler->running) {
        g_scheduler->now_us = _sched_now_us();
        xt_scheduler_timer_tick(g_scheduler->now_us);
        xt_net_sched_poll();   // socket 就绪轮询:唤醒 fiber I/O 挂起者(注册表空时零开销)
        XTFiber* f = xt_scheduler_dequeue();
        if (!f) {
            int64_t next_wake = 0;
            SCHED_LOCK();
            // 队列判空必须与唤醒检查同一把锁内完成:worker 的 wake_task 也持该锁,
            // 否则「dequeue 空 → worker 入队 → 扫描未见 WAITING → 退出」的交错会永久丢失唤醒(实测间歇死锁)
            if (g_scheduler->ready_head != NULL) { SCHED_UNLOCK(); continue; }
            if (g_scheduler->timer_count > 0) {
                next_wake = g_scheduler->timer_heap[0]->wakeup_at - g_scheduler->now_us;
                if (next_wake < 0) next_wake = 0;
            }
            if (next_wake == 0) {
                int has_waiting = 0;
                for (int i = 0; i < g_scheduler->fiber_count; i++)
                    if (g_scheduler->fibers[i].status == XT_FIBER_WAITING) { has_waiting = 1; break; }
                SCHED_UNLOCK();
                if (has_waiting) {
#if defined(_WIN32)
                    // 事件驱动等待:worker 完成时 SetEvent 立即唤醒;1ms 超时仅作丢失信号的兜底
                    if (g_sched_wake_event) { WaitForSingleObject(g_sched_wake_event, 1); }
                    else { _sched_sleep_us(1000); }
#else
                    _sched_sleep_us(1000);
#endif
                    // 丢失唤醒兜底:以 1ms 节奏把所有 WAITING fiber 重新入队重试。
                    // 挂起路径(try_wait 之后、wait_task 生效前后)存在任务已完成却无人唤醒的窗口;
                    // 重试幂等:未就绪者会再次 park,已就绪者经 prologue/重试点继续。
                    SCHED_LOCK();
                    for (int i = 0; i < g_scheduler->fiber_count; i++) {
                        XTFiber* wf = &g_scheduler->fibers[i];
                        if (wf->status == XT_FIBER_WAITING) {
                            wf->status = XT_FIBER_READY;
                            wf->wait_target = NULL;
                            _sched_enqueue_nolock(wf);
                        }
                    }
                    SCHED_UNLOCK();
                }
                else {
                    // drain(仅主线程):fiber 全静止还不能退——线程池可能还有排队/执行中的异步任务
                    // (xt_async_spawn;它们可能反过来经 xt_async_wait 自旋等 fiber DONE),
                    // 故不是阻塞等待,而是不置退出标志、继续主循环保持驱动 fiber。
                    // worker 内驱动不 drain:在途任务含 worker 自己,等 busy 即自死锁。
                    // issue #142:同样有界——预算耗尽即置退出标志返回,避免常驻后台任务把
                    // main 末尾的 drain 变成永久循环(不杀任务,进程退出时 OS 回收)。
                    if (SCHED_IS_MAIN_THREAD() && xt_threadpool_busy_count() > 0) {
                        int64_t now = _sched_now_us();
                        if (drain_deadline == 0) drain_deadline = now + drain_budget_us;
                        if (now < drain_deadline) { _sched_sleep_us(1000); }
                        else { SCHED_LOCK(); if (g_scheduler->ready_head == NULL) { g_scheduler->running = 0; } SCHED_UNLOCK(); }
                    }
                    else { SCHED_LOCK(); if (g_scheduler->ready_head == NULL) { g_scheduler->running = 0; } SCHED_UNLOCK(); }
                }
            } else { SCHED_UNLOCK(); _sched_sleep_us(next_wake < 100 ? 100 : next_wake); }
            continue;
        }
        // 出队即 RUNNING:poll 若未 park/睡眠/让出就返回 PENDING(裸 ret 0),
        // 必须重新入队,否则 fiber 从所有簿记中消失(下游 等待 方将永久自旋)
        f->status = XT_FIBER_RUNNING;
        g_scheduler->current = f;
        int result = f->poll(f->state);
        g_scheduler->current = NULL;
        if (result != 0) {
            f->status = XT_FIBER_DONE;
            xt_scheduler_wake_task(f);
            xt_scheduler_wake_task((void*)(uintptr_t)(f - g_scheduler->fibers + 1));
        } else if (f->status == XT_FIBER_RUNNING) {
            f->status = XT_FIBER_READY;
            xt_scheduler_enqueue(f);
        }
    }
}

// 公开入口(ABI 不变):主线程等待线程池的预算取默认值/环境变量(见 _sched_drain_budget_us)。
void xt_scheduler_run() { _sched_run_budget(_sched_drain_budget_us()); }

// 非阻塞单步泵:给「主线程长期自有循环」(如 UI 帧循环)一个驱动 fiber 的入口——
// scheduler_run 全静止才返回,主线程进 UI 主循环后永不调用它,fiber 将整体饿死(实测:
// 窗口程序里 fiber 时.睡 永不触发,纯 60fps 循环同病)。本函数跑一拍即返:
// 同一单驱动守卫(他处正在驱动则直接返回,由对方继续驱动);
// timer_tick + socket 就绪轮询 + 逐一出队就绪 fiber(上限 64 防自让出死循环);
// 末尾 WAITING 重试扫(丢失唤醒兜底,与 scheduler_run 同策略,幂等;定时挂起者状态为
// SLEEPING 非 WAITING,天然不受扫描影响)。
void xt_scheduler_step() {
    if (!g_scheduler) return;
    SCHED_LOCK();
    if (g_scheduler->running) { SCHED_UNLOCK(); return; }
    g_scheduler->running = 1;
    SCHED_UNLOCK();
    g_scheduler->now_us = _sched_now_us();
    xt_scheduler_timer_tick(g_scheduler->now_us);
    xt_net_sched_poll();
    for (int i = 0; i < 64; i++) {
        XTFiber* f = xt_scheduler_dequeue();
        if (!f) break;
        f->status = XT_FIBER_RUNNING;
        g_scheduler->current = f;
        int result = f->poll(f->state);
        g_scheduler->current = NULL;
        if (result != 0) {
            f->status = XT_FIBER_DONE;
            xt_scheduler_wake_task(f);
            xt_scheduler_wake_task((void*)(uintptr_t)(f - g_scheduler->fibers + 1));
        } else if (f->status == XT_FIBER_RUNNING) {
            f->status = XT_FIBER_READY;
            xt_scheduler_enqueue(f);
        }
    }
    // 丢失唤醒兜底:挂起路径存在「任务已完成却无人唤醒」的窗口;重试幂等,
    // 未就绪者 poll 时会再次 park,已入队者下一拍被驱动。
    SCHED_LOCK();
    for (int i = 0; i < g_scheduler->fiber_count; i++) {
        XTFiber* wf = &g_scheduler->fibers[i];
        if (wf->status == XT_FIBER_WAITING) {
            wf->status = XT_FIBER_READY;
            wf->wait_target = NULL;
            _sched_enqueue_nolock(wf);
        }
    }
    g_scheduler->running = 0;
    SCHED_UNLOCK();
}
void xt_scheduler_yield() {
    SCHED_LOCK();
    if (g_scheduler->current) { g_scheduler->current->status = XT_FIBER_READY; _sched_enqueue_nolock(g_scheduler->current); }
    SCHED_UNLOCK();
}
void xt_scheduler_sleep_us(int64_t us) {
    if (g_scheduler->current) { xt_scheduler_timer_add(g_scheduler->current, g_scheduler->now_us + us); }
}
void xt_scheduler_wait_task(void* task) {
    SCHED_LOCK();
    if (g_scheduler->current) { g_scheduler->current->status = XT_FIBER_WAITING; g_scheduler->current->wait_target = task; }
    SCHED_UNLOCK();
}
void xt_scheduler_wake_task(void* task) {
    if (!g_scheduler) return;
    SCHED_LOCK();
    for (int i = 0; i < g_scheduler->fiber_count; i++) {
        XTFiber* f = &g_scheduler->fibers[i];
        if (f->status == XT_FIBER_WAITING && f->wait_target == task) {
            f->status = XT_FIBER_READY; f->wait_target = NULL; _sched_enqueue_nolock(f);
        }
    }
    SCHED_UNLOCK();
#if defined(_WIN32)
    if (g_sched_wake_event) SetEvent(g_sched_wake_event);  // 通知空闲等待中的调度器立即醒来
#endif
}
void xt_fiber_set_result(uintptr_t v) {
    if (!g_scheduler || !g_scheduler->current) return;
    // 属主移交:poll 内 返 表达式的 +1 引用直接移交 fiber 结果槽,不再额外 retain(防双重引用泄漏);
    // 覆盖时释放旧值(防御 fiber 槽位复用/多次 返)。
    SCHED_LOCK();
    XTValue old = g_scheduler->current->result;
    g_scheduler->current->result = v;
    SCHED_UNLOCK();
    if (old) xt_release(old);
}

void xt_init() {
#ifdef _WIN32
    SetConsoleOutputCP(65001);   // 将 Windows 控制台输出切换到 UTF-8
    setlocale(LC_ALL, ".UTF8");  // 设置 C 运行时区域，增强 UTF-8 兼容性
    fflush(stdout);              // 清空初始缓冲区
#endif
    XT_CHAN_MUTEX_INIT(&g_weak_mutex);  // 初始化弱引用全局锁
    g_main_thread_id = XT_THREAD_SELF(); // 记录主线程,供通道阻塞时的调度器泵送判定
#if !defined(_WIN32)
    g_main_thread_id_set = 1;            // POSIX 主线程标志:SCHED_IS_MAIN_THREAD 依赖(修复 #31——此前恒假,drain 不生效)
#endif
    xt_threadpool_init(0);              // 初始化线程池（0=自动检测CPU核数）
    xt_net_init();                      // 初始化网络子系统
    // 用户态调度器(65535 fiber 池约 4MB)改为首次 spawn 时懒初始化,见 xt_scheduler_spawn
}

/**
 * @brief 初始化命令行参数列表
 * 
 * 将 C 风格的 argc/argv 转换为玄铁内置的数组对象。
 */
void xt_init_args(int argc, char** argv) {
#ifdef _WIN32
    // Windows 下优先尝试获取 Unicode 命令行参数并转换为 UTF-8
    int wargc;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv) {
        g_xt_args = xt_array_new(wargc);
        for (int i = 0; i < wargc; i++) {
            int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
            if (utf8_len > 0) {
                char* utf8_str = (char*)malloc(utf8_len);
                WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, utf8_str, utf8_len, NULL, NULL);
                XTString* s = xt_string_new(utf8_str);
                xt_array_append(g_xt_args, (XTValue)s);
                xt_release((XTValue)s);
                free(utf8_str);
            } else {
                XTString* s = xt_string_new("");
                xt_array_append(g_xt_args, (XTValue)s);
                xt_release((XTValue)s);
            }
        }
        LocalFree(wargv);
        return;
    }
#endif

    // 非 Windows 平台或获取 Unicode 参数失败：使用标准的 argc/argv
    g_xt_args = xt_array_new(argc);
    for (int i = 0; i < argc; i++) {
        if (argv[i]) {
            XTString* s = xt_string_new(argv[i]);
            xt_array_append(g_xt_args, (XTValue)s);
            xt_release((XTValue)s);
        } else {
            XTString* s = xt_string_new("");
            xt_array_append(g_xt_args, (XTValue)s);
            xt_release((XTValue)s);
        }
    }
}

/**
 * @brief 获取命令行参数列表 (供玄铁代码调用)
 * 
 * 返回的是一个玄铁数组对象指针。
 */
XTValue xt_get_args() {
    if (g_xt_args == XT_NULL) {
        return xt_array_new(0);
    }
    xt_retain(g_xt_args); // 增加引用计数，遵循玄铁的“返回即持有”原则
    return g_xt_args;
}

static XTString* xt_arg_string_at(size_t index) {
    if (g_xt_args == XT_NULL || !xt_is_real_ptr(g_xt_args)) return NULL;
    XTObject* obj = (XTObject*)g_xt_args;
    if (obj->type_id != XT_TYPE_ARRAY) return NULL;
    XTArray* arr = (XTArray*)g_xt_args;
    if (index >= arr->length) return NULL;
    XTValue v = (XTValue)arr->elements[index];
    if (!xt_is_real_ptr(v) || ((XTObject*)v)->type_id != XT_TYPE_STRING) return NULL;
    return (XTString*)v;
}

static XTString* xt_arg_key(XTValue key_val) {
    if (!xt_is_real_ptr(key_val)) return NULL;
    if (((XTObject*)key_val)->type_id != XT_TYPE_STRING) return NULL;
    XTString* key = (XTString*)key_val;
    if (!key->data) return NULL;
    const char* p = key->data;
    while (*p == '-') p++;
    if (*p == '\0') return NULL;
    return xt_string_new(p);
}

// 系统.参数个数() → 整(含第 0 项程序自身路径)
XTValue xt_sys_arg_count(XTValue unused) {
    (void)unused;
    if (g_xt_args == XT_NULL) return XT_FROM_INT(0);
    return XT_FROM_INT((int64_t)xt_array_length(g_xt_args));
}

// 系统.取参数(序号) → 字;0 为程序自身路径,越界/非串返空串
XTValue xt_sys_arg_at(XTValue index_val) {
    int64_t index = xt_to_int(index_val);
    if (index < 0) return (XTValue)xt_string_new("");
    XTString* hit = xt_arg_string_at((size_t)index);
    return (XTValue)xt_string_new(hit ? hit->data : "");
}

// 系统.取参数值(名称) → 字;支持 --名=值 / --名 值 / 名=值
XTValue xt_sys_arg_value(XTValue key_val) {
    XTString* key = xt_arg_key(key_val);
    if (!key) return (XTValue)xt_string_new("");
    size_t n = xt_array_length(g_xt_args);
    const char* k = key->data;
    size_t klen = strlen(k);
    XTString* found = NULL;
    for (size_t i = 1; i < n && !found; i++) {
        XTString* a = xt_arg_string_at(i);
        if (!a || !a->data) continue;
        const char* p = a->data;
        size_t plen = strlen(p);
        // --键=值 / 键=值
        const char* eq = strchr(p, '=');
        if (eq) {
            size_t keylen = (size_t)(eq - p);
            const char* start = p;
            if (keylen > 0 && start[0] == '-') { start++; keylen--; if (keylen > 0 && start[0] == '-') { start++; keylen--; } }
            if (keylen == klen && strncmp(start, k, klen) == 0) {
                found = xt_string_new(eq + 1);
                break;
            }
        }
        // --键 / 键 后跟一个值
        if (plen == klen + 2 && p[0] == '-' && p[1] == '-' && strncmp(p + 2, k, klen) == 0) {
            XTString* next = xt_arg_string_at(i + 1);
            if (next && next->data && next->data[0] != '-') { found = xt_string_new(next->data); break; }
        }
        if (plen == klen + 1 && p[0] == '-' && strncmp(p + 1, k, klen) == 0) {
            XTString* next = xt_arg_string_at(i + 1);
            if (next && next->data && next->data[0] != '-') { found = xt_string_new(next->data); break; }
        }
    }
    xt_release((XTValue)key);
    return (XTValue)(found ? found : xt_string_new(""));
}

// 系统.有参数?(名称) → 布尔
XTValue xt_sys_arg_has(XTValue key_val) {
    XTString* key = xt_arg_key(key_val);
    if (!key) return XT_FALSE;
    size_t n = xt_array_length(g_xt_args);
    const char* k = key->data;
    size_t klen = strlen(k);
    int hit = 0;
    for (size_t i = 1; i < n && !hit; i++) {
        XTString* a = xt_arg_string_at(i);
        if (!a || !a->data) continue;
        const char* p = a->data;
        size_t plen = strlen(p);
        if (plen == klen + 2 && p[0] == '-' && p[1] == '-' && strncmp(p + 2, k, klen) == 0) { hit = 1; break; }
        if (plen == klen + 1 && p[0] == '-' && strncmp(p + 1, k, klen) == 0) { hit = 1; break; }
        const char* eq = strchr(p, '=');
        if (eq) {
            size_t keylen = (size_t)(eq - p);
            const char* start = p;
            if (keylen > 0 && start[0] == '-') { start++; keylen--; if (keylen > 0 && start[0] == '-') { start++; keylen--; } }
            if (keylen == klen && strncmp(start, k, klen) == 0) { hit = 1; break; }
        }
    }
    xt_release((XTValue)key);
    return hit ? XT_TRUE : XT_FALSE;
}

// 系统.步进调度() → 空:非阻塞单步泵(UI/NUI 帧循环等主线程自有循环驱动 fiber)
XTValue xt_sys_step(XTValue unused) {
    (void)unused;
    xt_scheduler_step();
    return XT_NULL;
}


/**
 * @brief 获取当前工作目录(CWD)的绝对路径 (供玄铁代码调用)
 *
 * 语义与 shell 的 pwd 一致。存在的理由:驱动层需要"从 CWD 向上找项目根"这一步,
 * 而此前的实现是 spawn 子进程跑 cmd /c cd 或 pwd——多一次进程创建、且两条平台分支
 * 靠调用方自己选对(驱动层把平台判断写在平台探测之前,Windows 上必然选错成 pwd,
 * 命令不存在→执返回失败→.值读出空→错误被伪装成"未找到配置文件")。
 * 直接问操作系统,既消掉子进程,也消掉"选分支"这个出错点。
 * 返回玄铁字符串对象(UTF-8);取不到时返回空串(调用方据空串报错,不静默)。
 */
XTValue xt_cwd() {
#ifdef _WIN32
    // 先按固定缓冲取,路径超长(DWORD 回带所需长度)则按需扩容重取
    DWORD cap = MAX_PATH;
    wchar_t* wbuf = NULL;
    for (int attempt = 0; attempt < 2; attempt++) {
        wbuf = (wchar_t*)malloc((size_t)cap * sizeof(wchar_t));
        if (!wbuf) return (XTValue)xt_string_new("");
        DWORD n = GetCurrentDirectoryW(cap, wbuf);
        if (n == 0) { free(wbuf); return (XTValue)xt_string_new(""); }
        if (n < cap) break;                     // 成功取到
        free(wbuf); wbuf = NULL; cap = n + 1;   // 缓冲不足,按回带长度重来一次
    }
    if (!wbuf) return (XTValue)xt_string_new("");
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
    if (u8len <= 0) { free(wbuf); return (XTValue)xt_string_new(""); }
    char* u8 = (char*)malloc((size_t)u8len);
    if (!u8) { free(wbuf); return (XTValue)xt_string_new(""); }
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, u8, u8len, NULL, NULL);
    XTValue r = (XTValue)xt_string_new(u8);
    free(u8);
    free(wbuf);
    return r;
#else
    // POSIX:getcwd 缓冲不足时返回 NULL 且 errno=ERANGE,故按需扩容重试
    size_t cap = 512;
    char* buf = NULL;
    for (int attempt = 0; attempt < 2; attempt++) {
        buf = (char*)malloc(cap);
        if (!buf) return (XTValue)xt_string_new("");
        if (getcwd(buf, cap) != NULL) break;
        free(buf); buf = NULL;
        if (errno != ERANGE) return (XTValue)xt_string_new("");
        cap *= 4;
    }
    if (!buf) return (XTValue)xt_string_new("");
    XTValue r = (XTValue)xt_string_new(buf);
    free(buf);
    return r;
#endif
}

/**
 * @brief 获取当前可执行文件的绝对路径 (供玄铁代码调用)
 *
 * 用于编译器/驱动按自身所在目录定位运行时等随包文件,
 * 而不是依赖调用方的当前工作目录(CWD 相对路径在任意目录调用时必炸)。
 * 返回玄铁字符串对象(UTF-8)。
 */
XTValue xt_self_path() {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, wpath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return (XTValue)xt_string_new("");
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, NULL, 0, NULL, NULL);
    if (u8len <= 0) return (XTValue)xt_string_new("");
    char* u8 = (char*)malloc(u8len);
    WideCharToMultiByte(CP_UTF8, 0, wpath, -1, u8, u8len, NULL, NULL);
    XTValue r = (XTValue)xt_string_new(u8);
    free(u8);
    return r;
#elif defined(__APPLE__)
    // macOS 无 /proc 文件系统,readlink("/proc/self/exe") 恒失败;_NSGetExecutablePath 可得路径
    // (可能为相对路径,realpath 归一;缓冲不足时 size 回带所需字节数,>4096 视为失败)
    {
        char buf[4096];
        uint32_t size = sizeof(buf);
        if (_NSGetExecutablePath(buf, &size) != 0) return (XTValue)xt_string_new("");
        char real[4096];
        if (realpath(buf, real) == NULL) return (XTValue)xt_string_new("");
        return (XTValue)xt_string_new(real);
    }
#elif defined(__linux__)
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return (XTValue)xt_string_new("");
    buf[n] = '\0';
    return (XTValue)xt_string_new(buf);
#else
#error "xt_self_path: 未支持的平台(仅 Windows/macOS/Linux)"
#endif
}

// 环境变量读取(宽字符版,免 cmd 子进程:UI 默认字体探测等用;
// 未设置/异常返回空字符串。cmd echo 方案会闪黑色终端窗口且慢,实测污染 GUI 程序启动)
XTValue xt_env_get(XTValue name_val) {
    if (!XT_IS_REAL_PTR(name_val)) return (XTValue)xt_string_new("");
    if (((XTObject*)name_val)->type_id != XT_TYPE_STRING) return (XTValue)xt_string_new("");
    XTString* ns = (XTString*)name_val;
#ifdef _WIN32
    wchar_t wname[256];
    int wn = MultiByteToWideChar(CP_UTF8, 0, ns->data, -1, wname, 256);
    if (wn <= 0) return (XTValue)xt_string_new("");
    wchar_t wbuf[32767];
    DWORD vn = GetEnvironmentVariableW(wname, wbuf, 32767);
    if (vn == 0 || vn >= 32767) return (XTValue)xt_string_new("");
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
    if (u8len <= 0) return (XTValue)xt_string_new("");
    char* u8 = (char*)malloc(u8len);
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, u8, u8len, NULL, NULL);
    XTValue r = (XTValue)xt_string_new(u8);
    free(u8);
    return r;
#else
    const char* v = getenv(ns->data);
    if (!v) return (XTValue)xt_string_new("");
    return (XTValue)xt_string_new(v);
#endif
}

// 调试模式开关
#define XT_DEBUG_MODE 0
#if XT_DEBUG_MODE
#define XT_DEBUG_PRINT(...) do { printf("DEBUG: " __VA_ARGS__); fflush(stdout); } while(0)
#else
#define XT_DEBUG_PRINT(...)
#endif

/**
 * @brief 跨平台字符串复制
 */
static char* xt_strdup(const char* s) {
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char* res = (char*)malloc(len);
    if (res) memcpy(res, s, len);
    return res;
}

/**
 * @brief 打印 64 位整数
 */
void xt_print_int(int64_t val) {
    printf("%" PRId64 "\n", val);
    fflush(stdout); // 实时刷新，确保输出顺序正确
}

/**
 * @brief FFI printf 安全包装器
 * 
 * 【重要】解决 MinGW 环境下的 ABI 兼容性问题。
 * 在 LLVM IR 中直接操作变参函数极易导致指针偏移。通过这个 C 包装器，
 * 我们利用 C 编译器的标准 ABI 处理逻辑来中转调用 printf。
 * 
 * @param fmt 格式化字符串对象 (XTString)
 * @param arg 传递给格式化字符串的参数
 */
int xt_ffi_printf(XTString* fmt, XTValue arg) {
    // 指针安全检查：防止从 LLVM 传来的指针是非法的堆地址
    if (!fmt || !xt_is_real_ptr((XTValue)fmt)) {
        return 0;
    }
    if (!fmt->data) return 0;
    
    // 使用 fprintf 指向 stdout，在 MinGW 环境下比直接 printf 更稳定
    int res = fprintf(stdout, fmt->data, arg);
    fflush(stdout);
    return res;
}

/**
 * @brief 创建标记整数 (Tagged Integer)
 * 
 * 玄铁不为普通整数分配堆内存。它直接将整数左移 1 位，并将 LSB 设为 1。
 * 这样 64 位空间可以存储 63 位有符号整数，且能与偶数地址的指针瞬间区分。
 */
XTValue xt_int_new(int64_t val) {
    return XT_FROM_INT(val);
}

/**
 * @brief 创建浮点数对象
 * 
 * 浮点数无法像整数那样做标记，因此需要分配堆对象。
 */
void* xt_float_new(double val) {
    typedef struct { XTObject header; double value; } XTFloat;
    XTFloat* obj = (XTFloat*)xt_malloc(sizeof(XTFloat), XT_TYPE_FLOAT);
    obj->value = val;
    return (void*)obj;
}

/**
 * @brief 创建通用外部句柄(批次五;原生包用——ARC 回收时经 dtor 释放 payload)
 */
XTHandle* xt_handle_new(void* payload, void (*dtor)(void*)) {
    XTHandle* h = (XTHandle*)xt_malloc(sizeof(XTHandle), XT_TYPE_HANDLE);
    h->payload = payload;
    h->dtor = dtor;
    return h;
}

/**
 * @brief 创建布尔值
 * 
 * 玄铁布尔值是单例常量：XT_TRUE(4), XT_FALSE(2)。
 */
XTValue xt_bool_new(int val) {
    return XT_FROM_BOOL(val);
}

/**
 * @brief 创建指定字节长度的字符串对象
 * 
 * 核心逻辑：
 * 1. 分配 XTString 结构体。
 * 2. 如果开启了 Arena，则从 Arena 分配数据区，并设置 data_in_arena 标志。
 * 3. 否则使用标准 malloc。
 */
// 字符串方法类型守卫(3号加固):内建字符串方法被误调到非字符串对象
// (结果/字典/数组/整数等)时,旧行为是按 XTString 结构乱读内存→段错误;
// 现明确报错退出(宁可报错不静默)。
static void xt_string_guard(XTValue v, const char* method) {
    if (XT_IS_REAL_PTR(v) && ((XTObject*)v)->type_id == XT_TYPE_STRING) return;
    fprintf(stderr, "运行时错误: 对非字符串值调用字符串方法 '%s'\n", method);
    fprintf(stderr, "  提示: 请确认该值是字符串;若是 结果 对象,先判 .成功 再取 .值\n");
    exit(1);
}

XTString* xt_string_new_len(const char* data, size_t len) {
    XTString* s = (XTString*)xt_malloc(sizeof(XTString), XT_TYPE_STRING);
    s->length = len;
    
    if (g_current_arena) {
        // 在 Arena 中分配数据，一次性回收，防止自举编译器产生数百万个小碎内存
        s->data = (char*)xt_arena_alloc_raw(len + 1);
        s->data_in_arena = 1;
        s->capacity = 0;           // arena 数据不可原地追加
    } else {
        s->data = (char*)malloc(len + 1);
        s->data_in_arena = 0;
        s->capacity = len;         // 堆数据:容量即长度(追加时触发倍增扩容)
    }
    
    if (s->data) {
        memcpy(s->data, data, len);
        s->data[len] = '\0'; // 强制 NULL 结尾，确保兼容 FFI
    }
    arena_stat_note_string(s->data, len, 0, 0, 0);
    return s;
}

/**
 * @brief 从 C 字符串创建玄铁字符串
 */
XTString* xt_string_new(const char* data) {
    if (!data) data = "";
    return xt_string_new_len(data, strlen(data));
}

/**
 * @brief 字面量字符串缓存(M2 P0)
 *
 * 仅 Arena 模式缓存:编译器为每个 @str.N 生成 i64 缓存槽,首次执行创建 XTString
 * (Arena 对象本身就是 IMMORTAL),后续返回同一对象,每个字面量只占一份。
 * 普通 ARC 程序不走缓存——字面量必须保持正常引用计数生命周期(弱引用归零、
 * 类字段默认值等语义依赖它),不能常驻 IMMORTAL。并发首次初始化用原子 CAS。
 */
XTValue xt_string_literal_len(const char* data, size_t len, int64_t* cache) {
    if (g_arena_stat_enabled_flag) arena_stat_note_literal(0);
    if (!cache || !g_current_arena) {
        // 普通 ARC 模式(或 C 调用):保持每次新建的旧语义
        return (XTValue)(uintptr_t)xt_string_new_len(data, len);
    }
    {
        int64_t cached = __atomic_load_n(cache, __ATOMIC_ACQUIRE);
        if (cached != 0) {
            if (g_arena_stat_enabled_flag) arena_stat_note_literal(1);
            XTValue v = (XTValue)(uintptr_t)cached;
            xt_retain(v);
            return v;
        }
    }
    XTString* s = xt_string_new_len(data, len);
    XTValue v = (XTValue)(uintptr_t)s;
    {
        int64_t expected = 0;
        if (!__atomic_compare_exchange_n(cache, &expected, (int64_t)(uintptr_t)s,
                                         0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            // 另一线程先缓存:释放本次多余对象(Arena 下为空操作),返回赢家
            xt_release(v);
            XTValue win = (XTValue)(uintptr_t)expected;
            xt_retain(win);
            return win;
        }
        xt_retain_forever(v);
        if (g_arena_stat_enabled_flag) arena_stat_note_literal(2);
    }
    return v;
}

/**
 * @brief 从单个字符字节创建字符串
 */
// ---- Arena 短字符串缓存/驻留(M2 P2) ----
// 词法器的「字符列表」(遍历 字符 于 源)、字符串索引、.截取 与 字(整数) 转换会反复
// 产生相同短串;Arena 模式下按内容共享同一 XTString(ASCII 直接表 + 短串哈希表),
// 普通 ARC 模式不缓存,保持原语义。Arena 切换/销毁时重置缓存,避免悬挂指针。
#define XT_ARENA_CHAR_ASCII 128
#define XT_ARENA_SHORT_MAX  32
#define XT_ARENA_SHORT_SLOTS 8192
typedef struct {
    unsigned char len;
    char bytes[XT_ARENA_SHORT_MAX];
    XTString* str;
} XTArenaShortSlot;
static XTArena* g_arena_char_owner = NULL;
static XTString* g_arena_ascii_chars[XT_ARENA_CHAR_ASCII];
static XTString* g_arena_empty_str = NULL;
static XTArenaShortSlot g_arena_short_slots[XT_ARENA_SHORT_SLOTS];

static XTString* xt_string_intern_short(const char* data, size_t len) {
    if (!g_current_arena || len > XT_ARENA_SHORT_MAX) return xt_string_new_len(data, len);
    if (g_arena_char_owner != g_current_arena) {
        memset(g_arena_ascii_chars, 0, sizeof(g_arena_ascii_chars));
        memset(g_arena_short_slots, 0, sizeof(g_arena_short_slots));
        g_arena_empty_str = NULL;
        g_arena_char_owner = g_current_arena;
    }
    if (len == 0) {
        if (!g_arena_empty_str) g_arena_empty_str = xt_string_new_len("", 0);
        return g_arena_empty_str;
    }
    if (len == 1) {
        unsigned char c = (unsigned char)data[0];
        if (c < XT_ARENA_CHAR_ASCII) {
            XTString* s = g_arena_ascii_chars[c];
            if (s) return s;
            s = xt_string_new_len(data, 1);
            g_arena_ascii_chars[c] = s;
            return s;
        }
    }
    unsigned long h = 2166136261u;
    size_t i;
    for (i = 0; i < len; i++) {
        h ^= (unsigned char)data[i];
        h *= 16777619u;
    }
    size_t idx = (size_t)(h & (XT_ARENA_SHORT_SLOTS - 1));
    int probe;
    for (probe = 0; probe < 16; probe++) {
        XTArenaShortSlot* slot = &g_arena_short_slots[idx];
        if (slot->str == NULL) {
            XTString* s = xt_string_new_len(data, len);
            slot->len = (unsigned char)len;
            memcpy(slot->bytes, data, len);
            slot->str = s;
            return s;
        }
        if (slot->len == (unsigned char)len &&
            memcmp(slot->bytes, data, len) == 0) {
            return slot->str;
        }
        idx = (idx + 1) & (XT_ARENA_SHORT_SLOTS - 1);
    }
    return xt_string_new_len(data, len);
}

static XTString* xt_string_char_cached(const char* data, int len) {
    return xt_string_intern_short(data, (size_t)len);
}

XTString* xt_string_from_char(char c) {
    char buf[2] = {c, '\0'};
    return xt_string_char_cached(buf, 1);
}

/**
 * @brief Unicode 码点 → UTF-8 字符串(输入栏接收 获字符 的码点用;支持 1-4 字节全范围)
 */
XTValue xt_string_from_codepoint(XTValue cp_val) {
    if (!XT_IS_INT(cp_val)) return (XTValue)xt_string_new("");
    int64_t cp = XT_TO_INT(cp_val);
    char buf[5];
    int n = 0;
    // 非法范围(负值/超过 U+10FFFF)统一替换为 U+FFFD,再按 3 字节编码
    if (cp < 0 || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80) { buf[n++] = (char)cp; }
    else if (cp < 0x800) { buf[n++] = (char)(0xC0 | (cp >> 6)); buf[n++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { buf[n++] = (char)(0xE0 | (cp >> 12)); buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[n++] = (char)(0x80 | (cp & 0x3F)); }
    else {
        buf[n++] = (char)(0xF0 | (cp >> 18)); buf[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[n++] = (char)(0x80 | (cp & 0x3F));
    }
    buf[n] = '\0';
    return (XTValue)xt_string_new_len(buf, (size_t)n);
}

/**
 * @brief 获取 UTF-8 字符 (逻辑字符)
 * 
 * 考虑到 UTF-8 是变长编码，本函数通过位模式判断字符边界。
 * @return XTValue 包含该 UTF-8 字符的新字符串对象。
 */
XTValue xt_string_get_char(XTValue str_val, int64_t index) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "字符");  // 3号加固:指针但非字符串(结果/字典等)明确报错,不再静默/段错误
    
    XTString* s = (XTString*)str_val;
    if (index < 0) xt_index_negative(index);
    
    const char* p = s->data;
    int64_t current = 0;
    // 算法：遍历字节，识别 UTF-8 前缀位以跳转到下一个字符
    while (*p && current < index) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x80) p += 1;
        else if ((c & 0xE0) == 0xC0) p += 2;
        else if ((c & 0xF0) == 0xE0) p += 3;
        else if ((c & 0xF8) == 0xF0) p += 4;
        else p += 1; 
        current++;
    }
    
    if (!*p) return XT_NULL;
    
    // 确定当前字符的字节长度
    int len = 0;
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) len = 1;
    else if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    else len = 1;
    
    char buf[5] = {0};
    for (int i = 0; i < len && p[i]; i++) buf[i] = p[i];
    
    return (XTValue)xt_string_char_cached(buf, len);
}

/**
 * @brief 字符串 → 逻辑字符数组 (单次遍历 O(n);供 遍历 语句高效迭代)
 * 原 遍历 逐字调用 xt_string_get_char(每次从头走 UTF-8 边界,O(n) 一个),
 * 整串迭代退化为 O(n²)(自举实测:50 万字符 109 秒)。
 */
XTValue xt_string_chars(XTValue str_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "遍历");
    XTString* s = (XTString*)str_val;
    // M2 P2:先数字符数并按最终容量建数组,避免逐字符追加时倍增扩容在 Arena 中留下旧缓冲
    size_t nchars = 0;
    {
        const char* q = s->data;
        const char* qend = s->data + s->length;
        while (q < qend) {
            unsigned char c = (unsigned char)*q;
            if (c < 0x80) q += 1;
            else if ((c & 0xE0) == 0xC0) q += 2;
            else if ((c & 0xF0) == 0xE0) q += 3;
            else if ((c & 0xF8) == 0xF0) q += 4;
            else q += 1;
            nchars++;
        }
    }
    XTValue arr = xt_array_new((int64_t)(nchars > 0 ? nchars : 1));
    const char* p = s->data;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        int len = 1;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        char buf[5] = {0};
        for (int i = 0; i < len && p[i]; i++) buf[i] = p[i];
        XTValue cs = (XTValue)xt_string_char_cached(buf, len);
        xt_array_append(arr, cs);
        xt_release(cs);
        p += len;
    }
    return arr;
}

/**
 * @brief 获取指定偏移处的原始字节
 */
XTValue xt_string_get_byte(XTValue str_val, int64_t byte_index) {
    if (str_val == XT_NULL) return XT_FROM_INT(0);
    xt_string_guard(str_val, "字节");
    
    XTString* s = (XTString*)str_val;
    if (byte_index < 0 || (size_t)byte_index >= s->length) return XT_FROM_INT(0);
    
    unsigned char b = (unsigned char)s->data[byte_index];
    return XT_FROM_INT((int64_t)b);
}

/**
 * @brief 获取字节长度 (返回标记整数)
 */
XTValue xt_string_byte_length(XTValue str_val) {
    if (str_val == XT_NULL) return XT_FROM_INT(0);
    xt_string_guard(str_val, "字节数");
    
    XTString* s = (XTString*)str_val;
    return XT_FROM_INT((int64_t)s->length);
}

/**
 * @brief 获取逻辑字符总数
 */
XTValue xt_string_char_count(XTValue str_val) {
    if (str_val == XT_NULL) return XT_FROM_INT(0);
    xt_string_guard(str_val, "长度");
    
    XTString* s = (XTString*)str_val;
    const char* p = s->data;
    const char* end = s->data + s->length;   // issue #80:按长度走,内嵌 NUL 不再截断
    int64_t count = 0;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x80) p += 1;
        else if ((c & 0xE0) == 0xC0) p += 2;
        else if ((c & 0xF0) == 0xE0) p += 3;
        else if ((c & 0xF8) == 0xF0) p += 4;
        else p += 1;
        count++;
    }
    return XT_FROM_INT(count);
}

/**
 * @brief 字符串转十六进制转义格式
 * 
 * 用于编译器生成 LLVM IR 时的常量字面量转换（如 "中" -> "\E4\B8\AD"）。
 */
XTValue xt_string_to_hex_string(XTValue str_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "转十六进制");
    XTString* s = (XTString*)str_val;

    size_t new_len = s->length * 3;
    char* buf = (char*)malloc(new_len + 1);
    char* p = buf;
    const char* hex = "0123456789ABCDEF";

    for (size_t i = 0; i < s->length; i++) {
        unsigned char b = (unsigned char)s->data[i];
        *p++ = '\\';
        *p++ = hex[b >> 4];
        *p++ = hex[b & 0x0F];
    }
    *p = '\0';

    XTString* res = xt_string_new_len(buf, new_len);
    free(buf);
    return (XTValue)res;
}

/* ── URL 编解码与字节→字符串(内置:URL编码 / URL解码 / 字节到字符串)───────────────
   设计纪律(与 解() 的非字符串守卫同规):类型不对/转义非法/UTF-8 非法一律明确报错退出,
   绝不静默产出坏字符串——字符串类型契约是 UTF-8,放坏字节进去会污染后续 字符/截取/分割。 */

/* UTF-8 严格校验:全合法返回 (size_t)-1;否则返回首个非法字节的偏移。
   拒绝:0x80-0xC1 / 0xF5-0xFF 首字节、续字节不足或格式错、E0/F0 过长编码、
        F4 超界(>U+10FFFF)、ED A0-BF 代理区。 */
static size_t xt_utf8_bad_offset(const uint8_t* p, size_t n);
// 公共入口:源文件编码体检。返回首个非法 UTF-8 字节偏移,全合法返回 -1。
// 供编译器在读取源码后立即调用:GBK/ANSI 文件若继续往下词法分析,报出来的是
// 「未知标识符」「未闭合的字符串字面量」这类误导性错误(用户看不出是编码问题)。
int64_t xt_utf8_invalid_offset(XTValue str_val) {
    if (!XT_IS_REAL_PTR(str_val) || ((XTObject*)str_val)->type_id != XT_TYPE_STRING) return XT_FROM_INT(-1);
    XTString* s = (XTString*)str_val;
    size_t bad = xt_utf8_bad_offset((const uint8_t*)s->data, s->length);
    if (bad == (size_t)-1) return XT_FROM_INT(-1);
    return XT_FROM_INT((int64_t)bad);
}
static size_t xt_utf8_bad_offset(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = p[i];
        if (c < 0x80) { i += 1; continue; }
        size_t need;
        uint32_t cp, lo, hi;
        if (c >= 0xC2 && c <= 0xDF)      { need = 1; cp = c & 0x1Fu; lo = 0x80;    hi = 0x7FF; }
        else if (c >= 0xE0 && c <= 0xEF) { need = 2; cp = c & 0x0Fu; lo = 0x800;   hi = 0xFFFF; }
        else if (c >= 0xF0 && c <= 0xF4) { need = 3; cp = c & 0x07u; lo = 0x10000; hi = 0x10FFFF; }
        else return i;                                    /* 非法首字节 */
        if (i + need >= n) return i;                      /* 续字节缺失 */
        for (size_t k = 1; k <= need; k++) {
            if ((p[i + k] & 0xC0) != 0x80) return i;      /* 续字节格式错 */
            cp = (cp << 6) | (uint32_t)(p[i + k] & 0x3F);
        }
        if (cp < lo || cp > hi) return i;                 /* 过长编码 / 超出 Unicode 范围 */
        if (cp >= 0xD800 && cp <= 0xDFFF) return i;       /* 代理区码点 */
        i += need + 1;
    }
    return (size_t)-1;
}

/* 十六进制字符值;非十六进制返回 -1 */
static int xt_hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
    return -1;
}

/* URL 百分号编码(RFC 3986):unreserved(A-Z a-z 0-9 - _ . ~)直通,其余按 UTF-8 字节转 %XX(大写)。
   空格 → %20(非 form 的 +);空串 → 空串。 */
XTValue xt_url_encode(XTValue str_val) {
    xt_string_guard(str_val, "URL编码");
    XTString* s = (XTString*)str_val;
    char* buf = (char*)malloc(s->length * 3 + 1);
    if (!buf) { fprintf(stderr, "运行时错误: URL编码 内存不足\n"); exit(1); }
    static const char* hex = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < s->length; i++) {
        unsigned char c = (unsigned char)s->data[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            buf[o++] = (char)c;
        } else {
            buf[o++] = '%'; buf[o++] = hex[c >> 4]; buf[o++] = hex[c & 0x0F];
        }
    }
    buf[o] = '\0';
    XTString* res = xt_string_new_len(buf, o);
    free(buf);
    return (XTValue)res;
}

/* URL 百分号解码:%XX(十六进制大小写均可)→ 原字节;'+' 原样保留(RFC 3986,不做 form 的空格还原)。
   转义不完整或非十六进制 → 报错退出;解码结果须为合法 UTF-8(否则报错退出,偏移含在提示里)。 */
XTValue xt_url_decode(XTValue str_val) {
    xt_string_guard(str_val, "URL解码");
    XTString* s = (XTString*)str_val;
    uint8_t* buf = (uint8_t*)malloc(s->length + 1);
    if (!buf) { fprintf(stderr, "运行时错误: URL解码 内存不足\n"); exit(1); }
    size_t o = 0, i = 0;
    while (i < s->length) {
        unsigned char c = (unsigned char)s->data[i];
        if (c == '%') {
            if (i + 3 > s->length) {
                fprintf(stderr, "运行时错误: URL解码 转义不完整(%% 后需两位十六进制)\n");
                fprintf(stderr, "  偏移: %zu(字符串总长 %zu)。原文: %s\n", i, s->length, s->data);
                exit(1);
            }
            int h1 = xt_hex_val((unsigned char)s->data[i + 1]);
            int h2 = xt_hex_val((unsigned char)s->data[i + 2]);
            if (h1 < 0 || h2 < 0) {
                fprintf(stderr, "运行时错误: URL解码 非法转义(%%%c%c 不是十六进制)\n",
                        s->data[i + 1], s->data[i + 2]);
                fprintf(stderr, "  偏移: %zu。原文: %s\n", i, s->data);
                exit(1);
            }
            buf[o++] = (uint8_t)(h1 * 16 + h2);
            i += 3;
        } else {
            buf[o++] = c;
            i += 1;
        }
    }
    size_t bad = xt_utf8_bad_offset(buf, o);
    if (bad != (size_t)-1) {
        fprintf(stderr, "运行时错误: URL解码 结果不是合法 UTF-8(解码后第 %zu 字节起)\n", bad);
        fprintf(stderr, "  提示: %%XX 序列按字节解码;若确要任意二进制,请用 字节 流承载。\n");
        exit(1);
    }
    XTString* res = xt_string_new_len((const char*)buf, o);
    free(buf);
    return (XTValue)res;
}

/* 字节流 → 字符串:按 UTF-8 严格校验;非法字节(或非字节输入)明确报错退出,不静默产出坏字符串。 */
XTValue xt_bytes_to_string(XTValue bytes_val) {
    if (!XT_IS_REAL_PTR(bytes_val) || ((XTObject*)bytes_val)->type_id != XT_TYPE_BYTES) {
        fprintf(stderr, "运行时错误: 字节到字符串 收到非字节输入(实际类型: %s)\n",
                xt_type_label_zh(bytes_val));
        fprintf(stderr, "  提示: 只接受 字节 流;文本请直接用作 字。\n");
        exit(1);
    }
    XTBytes* b = (XTBytes*)bytes_val;
    size_t bad = xt_utf8_bad_offset(b->data, b->length);
    if (bad != (size_t)-1) {
        fprintf(stderr, "运行时错误: 字节到字符串 输入不是合法 UTF-8(第 %zu 字节起)\n", bad);
        fprintf(stderr, "  提示: 若为任意二进制,请勿转字符串;十六进制可用 转为十六进制。\n");
        exit(1);
    }
    return (XTValue)xt_string_new_len((const char*)b->data, b->length);
}

/**
 * @brief 迭代器辅助：获取下一个 UTF-8 字符
 */
XTString* xt_string_next_char(XTString* s, int64_t* offset) {
    if (!s || *offset >= (int64_t)s->length) return xt_string_new("");
    unsigned char* d = (unsigned char*)s->data + *offset;
    int len = 1;
    if (*d >= 0xf0) len = 4;
    else if (*d >= 0xe0) len = 3;
    else if (*d >= 0xc0) len = 2;
    
    if (*offset + len > (int64_t)s->length) len = (int)(s->length - *offset);
    
    char buf[5] = {0};
    memcpy(buf, d, len);
    *offset += len;
    return xt_string_new(buf);
}

/**
 * @brief 基础输出函数
 */
void xt_print_string(XTString* str) {
    if (!str) { printf("空\n"); return; }
    printf("%s\n", str->data);
}

void xt_print_bool(int val) {
    printf("%s\n", val ? "真" : "假");
}

void xt_print_float(double val) {
    printf("%g\n", val);
}

// ===== Arena 诊断统计（M1：XT_ARENA_STATS / XT_ARENA_TRACE）=====
// 仅诊断，默认关闭；不改变编译产物与行为。
//   XT_ARENA_STATS=1 : 销毁 Arena 时向 stderr 输出容量/已用/分配类型/大小分桶/Top 尺寸
//   XT_ARENA_TRACE=1 : 额外在每次 xt_arena_mark(阶段) 时即时输出一行（并含 summary）
// 说明：alloc 统计含所有 xt_arena_alloc_raw（含对象头）；objects 是其中经
// xt_arena_alloc 建对象的子集；扩容链块本身的容量只体现在 capacity/used。
#define XT_ARENA_STAT_PHASES  24
#define XT_ARENA_STAT_TYPES   32
#define XT_ARENA_STAT_BUCKETS 10
#define XT_ARENA_STAT_TOP     8
#define XT_ARENA_STAT_STR_BUCKETS 8
#define XT_ARENA_STAT_STR_SLOTS   4096
#define XT_ARENA_STAT_STR_SAMPLE  32
#define XT_ARENA_STAT_STR_STEP    16   /* 内容取样步长:每 16 个字符串取 1 个 */
#define XT_HEAP_DICT_CAP_BUCKETS  12
#define XT_HEAP_DICT_SIZE_BUCKETS 9

typedef struct {
    unsigned long long hash;
    unsigned long long count;
    size_t len;
    char sample[XT_ARENA_STAT_STR_SAMPLE + 1];
} XTArenaStrSlot;

typedef struct {
    char name[40];
    size_t used;
    size_t capacity;
    int blocks;
    unsigned long long str_count;
    size_t str_chars;
} XTArenaPhaseStat;

static struct {
    int ready;
    int enabled;
    int trace;
    unsigned long long allocs;
    unsigned long long objs;
    size_t alloc_bytes;
    size_t obj_bytes;
    unsigned long long type_count[XT_ARENA_STAT_TYPES];
    size_t type_bytes[XT_ARENA_STAT_TYPES];
    unsigned long long bucket_count[XT_ARENA_STAT_BUCKETS];
    size_t bucket_bytes[XT_ARENA_STAT_BUCKETS];
    size_t top_size[XT_ARENA_STAT_TOP];
    unsigned long long top_count[XT_ARENA_STAT_TOP];
    int top_n;
    unsigned long long str_count;
    size_t str_chars;
    unsigned long long str_new_count;
    size_t str_new_chars;
    unsigned long long str_concat_count;
    size_t str_concat_chars;
    unsigned long long str_concat_empty_left;
    size_t str_concat_empty_left_chars;
    unsigned long long str_concat_empty_right;
    size_t str_concat_empty_right_chars;
    unsigned long long lit_calls;
    unsigned long long lit_hits;
    unsigned long long lit_creates;
    unsigned long long str_len_count[XT_ARENA_STAT_STR_BUCKETS];
    size_t str_len_chars[XT_ARENA_STAT_STR_BUCKETS];
    XTArenaStrSlot str_slots[2][XT_ARENA_STAT_STR_SLOTS];
    XTArenaPhaseStat phases[XT_ARENA_STAT_PHASES];
    int phase_n;
    size_t last_used;
    // ---- Arena 外堆审计(字典桶/条目;M2 非 Arena 分配)----
    unsigned long long heap_dict_new;
    unsigned long long heap_inst_new;
    unsigned long long heap_dict_grow;
    unsigned long long heap_entry_add;
    unsigned long long heap_entry_remove;
    unsigned long long heap_entry_free;
    unsigned long long heap_dict_free;
    size_t heap_bucket_live;
    size_t heap_bucket_peak;
    size_t heap_entry_live;
    size_t heap_entry_peak;
    unsigned long long heap_cap_count[XT_HEAP_DICT_CAP_BUCKETS];
    size_t heap_cap_bytes[XT_HEAP_DICT_CAP_BUCKETS];
    unsigned long long heap_size_count[XT_HEAP_DICT_SIZE_BUCKETS];
    unsigned long long heap_snap_begin;
    unsigned long long heap_snap_rollback;
    unsigned long long heap_snap_records;
    unsigned long long heap_snap_undo;
    size_t heap_snap_log_peak;
    size_t heap_snap_log_cap;
} g_arena_stat;

static const char* const g_arena_bucket_names[XT_ARENA_STAT_BUCKETS] = {
    "<=64B", "<=256B", "<=1K", "<=4K", "<=16K",
    "<=64K", "<=256K", "<=1M", "<=4M", ">4M"
};
static const char* const g_arena_str_bucket_names[XT_ARENA_STAT_STR_BUCKETS] = {
    "0", "1-4", "5-8", "9-16", "17-32", "33-64", "65-128", ">128"
};
static const char* const g_heap_dict_cap_names[XT_HEAP_DICT_CAP_BUCKETS] = {
    "<=8", "<=16", "<=32", "<=64", "<=128", "<=256",
    "<=512", "<=1K", "<=2K", "<=4K", "<=8K", ">8K"
};
static const char* const g_heap_dict_size_names[XT_HEAP_DICT_SIZE_BUCKETS] = {
    "0", "1-4", "5-8", "9-16", "17-32", "33-64", "65-128", "129-256", ">256"
};

static const char* arena_stat_type_name(int id) {
    switch (id) {
        case XT_TYPE_INT: return "int";
        case XT_TYPE_FLOAT: return "float";
        case XT_TYPE_STRING: return "string";
        case XT_TYPE_BOOL: return "bool";
        case XT_TYPE_ARRAY: return "array";
        case XT_TYPE_DICT: return "dict";
        case XT_TYPE_INSTANCE: return "instance";
        case XT_TYPE_RESULT: return "result";
        case XT_TYPE_FUNCTION: return "function";
        case XT_TYPE_BYTES: return "bytes";
        case XT_TYPE_TASK: return "task";
        case XT_TYPE_CHANNEL: return "channel";
        case XT_TYPE_ARENA: return "arena";
        case XT_TYPE_SOCKET: return "socket";
        case XT_TYPE_FILE: return "file";
        case XT_TYPE_HANDLE: return "handle";
        case XT_TYPE_PROCESS: return "process";
        case XT_TYPE_BYTES_VIEW: return "bytes_view";
        default: return "other";
    }
}

static int arena_stat_bucket(size_t sz) {
    if (sz <= 64) return 0;
    if (sz <= 256) return 1;
    if (sz <= 1024) return 2;
    if (sz <= 4096) return 3;
    if (sz <= 16384) return 4;
    if (sz <= 65536) return 5;
    if (sz <= 262144) return 6;
    if (sz <= 1048576) return 7;
    if (sz <= 4194304) return 8;
    return 9;
}

static void arena_stat_init(void) {
    if (g_arena_stat.ready) return;
    g_arena_stat.ready = 1;
    const char* e = getenv("XT_ARENA_STATS");
    const char* t = getenv("XT_ARENA_TRACE");
    g_arena_stat.trace = (t && t[0] && strcmp(t, "0") != 0);
    g_arena_stat.enabled = g_arena_stat.trace || (e && e[0] && strcmp(e, "0") != 0);
    g_arena_stat_enabled_flag = g_arena_stat.enabled;
}

static void arena_stat_note_literal(int kind) {
    arena_stat_init();
    if (!g_arena_stat.enabled) return;
    if (kind == 0) g_arena_stat.lit_calls++;
    else if (kind == 1) g_arena_stat.lit_hits++;
    else g_arena_stat.lit_creates++;
}

// ---- Arena 外堆:字典桶/条目审计(M2 下一轮)----
static int heap_dict_cap_bucket(size_t cap) {
    if (cap <= 8) return 0;
    if (cap <= 16) return 1;
    if (cap <= 32) return 2;
    if (cap <= 64) return 3;
    if (cap <= 128) return 4;
    if (cap <= 256) return 5;
    if (cap <= 512) return 6;
    if (cap <= 1024) return 7;
    if (cap <= 2048) return 8;
    if (cap <= 4096) return 9;
    if (cap <= 8192) return 10;
    return 11;
}

static int heap_dict_size_bucket(size_t size) {
    if (size == 0) return 0;
    if (size <= 4) return 1;
    if (size <= 8) return 2;
    if (size <= 16) return 3;
    if (size <= 32) return 4;
    if (size <= 64) return 5;
    if (size <= 128) return 6;
    if (size <= 256) return 7;
    return 8;
}

static void heap_stat_dict_new(size_t cap, int is_inst) {
    arena_stat_init();
    if (!g_arena_stat.enabled) return;
    if (is_inst) g_arena_stat.heap_inst_new++;
    else g_arena_stat.heap_dict_new++;
    size_t bytes = cap * sizeof(XTDictEntry*);
    g_arena_stat.heap_bucket_live += bytes;
    if (g_arena_stat.heap_bucket_live > g_arena_stat.heap_bucket_peak)
        g_arena_stat.heap_bucket_peak = g_arena_stat.heap_bucket_live;
    g_arena_stat.heap_cap_count[heap_dict_cap_bucket(cap)]++;
    g_arena_stat.heap_cap_bytes[heap_dict_cap_bucket(cap)] += bytes;
    g_arena_stat.heap_size_count[0]++;
}

static void heap_stat_dict_grow(size_t oldcap, size_t newcap) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.heap_dict_grow++;
    g_arena_stat.heap_bucket_live = g_arena_stat.heap_bucket_live - oldcap * sizeof(XTDictEntry*) + newcap * sizeof(XTDictEntry*);
    if (g_arena_stat.heap_bucket_live > g_arena_stat.heap_bucket_peak)
        g_arena_stat.heap_bucket_peak = g_arena_stat.heap_bucket_live;
    g_arena_stat.heap_cap_count[heap_dict_cap_bucket(oldcap)]--;
    g_arena_stat.heap_cap_bytes[heap_dict_cap_bucket(oldcap)] -= oldcap * sizeof(XTDictEntry*);
    g_arena_stat.heap_cap_count[heap_dict_cap_bucket(newcap)]++;
    g_arena_stat.heap_cap_bytes[heap_dict_cap_bucket(newcap)] += newcap * sizeof(XTDictEntry*);
}

static void heap_stat_entry_add(size_t old_size, size_t new_size) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.heap_entry_add++;
    g_arena_stat.heap_entry_live += sizeof(XTDictEntry);
    if (g_arena_stat.heap_entry_live > g_arena_stat.heap_entry_peak)
        g_arena_stat.heap_entry_peak = g_arena_stat.heap_entry_live;
    g_arena_stat.heap_size_count[heap_dict_size_bucket(old_size)]--;
    g_arena_stat.heap_size_count[heap_dict_size_bucket(new_size)]++;
}

static void heap_stat_entry_remove(size_t old_size, size_t new_size) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.heap_entry_remove++;
    if (g_arena_stat.heap_entry_live >= sizeof(XTDictEntry))
        g_arena_stat.heap_entry_live -= sizeof(XTDictEntry);
    g_arena_stat.heap_size_count[heap_dict_size_bucket(old_size)]--;
    g_arena_stat.heap_size_count[heap_dict_size_bucket(new_size)]++;
}

static void heap_stat_entry_free(void) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.heap_entry_free++;
    if (g_arena_stat.heap_entry_live >= sizeof(XTDictEntry))
        g_arena_stat.heap_entry_live -= sizeof(XTDictEntry);
}

static void heap_stat_dict_free(size_t cap, size_t size) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.heap_dict_free++;
    if (g_arena_stat.heap_bucket_live >= cap * sizeof(XTDictEntry*))
        g_arena_stat.heap_bucket_live -= cap * sizeof(XTDictEntry*);
    if (g_arena_stat.heap_cap_count[heap_dict_cap_bucket(cap)] > 0)
        g_arena_stat.heap_cap_count[heap_dict_cap_bucket(cap)]--;
    if (g_arena_stat.heap_cap_bytes[heap_dict_cap_bucket(cap)] >= cap * sizeof(XTDictEntry*))
        g_arena_stat.heap_cap_bytes[heap_dict_cap_bucket(cap)] -= cap * sizeof(XTDictEntry*);
    if (g_arena_stat.heap_size_count[heap_dict_size_bucket(size)] > 0)
        g_arena_stat.heap_size_count[heap_dict_size_bucket(size)]--;
}

static void arena_stat_totals(XTArena* arena, size_t* out_used, size_t* out_cap, int* out_blocks) {
    size_t used = 0, cap = 0;
    int blocks = 0;
    XTArena* cur = arena;
    while (cur) {
        used += cur->offset;
        cap += cur->size;
        blocks++;
        cur = cur->next;
    }
    *out_used = used;
    *out_cap = cap;
    *out_blocks = blocks;
}

static void arena_stat_note_alloc(size_t size) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.allocs++;
    g_arena_stat.alloc_bytes += size;
    int b = arena_stat_bucket(size);
    g_arena_stat.bucket_count[b]++;
    g_arena_stat.bucket_bytes[b] += size;

    // 保留 Top N 种"不同大小"的分配（按大小降序），用于识别巨型字符串/数组
    int i;
    for (i = 0; i < g_arena_stat.top_n; i++) {
        if (g_arena_stat.top_size[i] == size) {
            g_arena_stat.top_count[i]++;
            return;
        }
    }
    if (g_arena_stat.top_n < XT_ARENA_STAT_TOP) {
        i = g_arena_stat.top_n++;
    } else if (size > g_arena_stat.top_size[XT_ARENA_STAT_TOP - 1]) {
        i = XT_ARENA_STAT_TOP - 1;
    } else {
        return;
    }
    g_arena_stat.top_size[i] = size;
    g_arena_stat.top_count[i] = 1;
    while (i > 0 && g_arena_stat.top_size[i] > g_arena_stat.top_size[i - 1]) {
        size_t ts = g_arena_stat.top_size[i - 1];
        unsigned long long tc = g_arena_stat.top_count[i - 1];
        g_arena_stat.top_size[i - 1] = g_arena_stat.top_size[i];
        g_arena_stat.top_count[i - 1] = g_arena_stat.top_count[i];
        g_arena_stat.top_size[i] = ts;
        g_arena_stat.top_count[i] = tc;
        i--;
    }
}

static void arena_stat_note_obj(size_t size, uint32_t type_id) {
    if (!g_arena_stat.enabled) return;
    g_arena_stat.objs++;
    g_arena_stat.obj_bytes += size;
    if (type_id < XT_ARENA_STAT_TYPES) {
        g_arena_stat.type_count[type_id]++;
        g_arena_stat.type_bytes[type_id] += size;
    }
}

static int arena_stat_str_len_bucket(size_t len) {
    if (len == 0) return 0;
    if (len <= 4) return 1;
    if (len <= 8) return 2;
    if (len <= 16) return 3;
    if (len <= 32) return 4;
    if (len <= 64) return 5;
    if (len <= 128) return 6;
    return 7;
}

// 字符串内容/长度画像:在 xt_string_new_len 与 xt_concat_raw 慢路径各调用一次。
// 长度分布全量统计;内容按 1/16 抽样进定长哈希表(线性探测 8 格,低计数槽可被替换),
// 用于回答"上亿个字符串到底是什么"。
static void arena_stat_note_string(const char* data, size_t len, int from_concat,
                                   int empty_left, int empty_right) {
    if (!g_arena_stat.enabled || !data) return;
    g_arena_stat.str_count++;
    g_arena_stat.str_chars += len;
    if (from_concat) {
        g_arena_stat.str_concat_count++;
        g_arena_stat.str_concat_chars += len;
        if (empty_left) {
            g_arena_stat.str_concat_empty_left++;
            g_arena_stat.str_concat_empty_left_chars += len;
        }
        if (empty_right) {
            g_arena_stat.str_concat_empty_right++;
            g_arena_stat.str_concat_empty_right_chars += len;
        }
    } else {
        g_arena_stat.str_new_count++;
        g_arena_stat.str_new_chars += len;
    }
    int b = arena_stat_str_len_bucket(len);
    g_arena_stat.str_len_count[b]++;
    g_arena_stat.str_len_chars[b] += len;

    unsigned long long kind_count = from_concat ? g_arena_stat.str_concat_count : g_arena_stat.str_new_count;
    if ((kind_count & (XT_ARENA_STAT_STR_STEP - 1)) != 0) return;
    unsigned long long h = 1469598103934665603ULL;
    size_t hn = (len < 128) ? len : 128;
    size_t i;
    for (i = 0; i < hn; i++) {
        h ^= (unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    h ^= (unsigned long long)len * 1099511628211ULL;

    size_t slen = (len < XT_ARENA_STAT_STR_SAMPLE) ? len : XT_ARENA_STAT_STR_SAMPLE;
    size_t idx = (size_t)(h & (XT_ARENA_STAT_STR_SLOTS - 1));
    int probe;
    for (probe = 0; probe < 8; probe++) {
        XTArenaStrSlot* slot = &g_arena_stat.str_slots[from_concat ? 1 : 0][idx];
        if (slot->count == 0) {
            slot->hash = h;
            slot->len = len;
            memcpy(slot->sample, data, slen);
            slot->sample[slen] = '\0';
            slot->count = 1;
            return;
        }
        if (slot->hash == h && slot->len == len &&
            memcmp(slot->sample, data, slen) == 0) {
            slot->count++;
            return;
        }
        if (slot->count < 16) {
            slot->hash = h;
            slot->len = len;
            memcpy(slot->sample, data, slen);
            slot->sample[slen] = '\0';
            slot->count = 1;
            return;
        }
        idx = (idx + 1) & (XT_ARENA_STAT_STR_SLOTS - 1);
    }
}

static void arena_stat_emit_mark(const char* name, int trace) {
    unsigned long long now_tick = 0;
#ifdef _WIN32
    now_tick = (unsigned long long)GetTickCount64();
#else
    {
        struct timespec _ts;
        clock_gettime(CLOCK_MONOTONIC, &_ts);
        now_tick = (unsigned long long)_ts.tv_sec * 1000ULL + (unsigned long long)_ts.tv_nsec / 1000000ULL;
    }
#endif
    static unsigned long long first_tick = 0;
    static unsigned long long last_tick = 0;
    if (first_tick == 0) first_tick = now_tick;
    unsigned long long dt_tick = (last_tick == 0) ? (now_tick - first_tick) : (now_tick - last_tick);
    last_tick = now_tick;
    size_t used = 0, cap = 0;
    int blocks = 0;
    if (g_current_arena) arena_stat_totals(g_current_arena, &used, &cap, &blocks);
    size_t delta = (used >= g_arena_stat.last_used) ? (used - g_arena_stat.last_used) : 0;
    g_arena_stat.last_used = used;
    if (g_arena_stat.phase_n < XT_ARENA_STAT_PHASES) {
        XTArenaPhaseStat* p = &g_arena_stat.phases[g_arena_stat.phase_n++];
        strncpy(p->name, name ? name : "(phase)", sizeof(p->name) - 1);
        p->name[sizeof(p->name) - 1] = '\0';
        p->used = used;
        p->capacity = cap;
        p->blocks = blocks;
        p->str_count = g_arena_stat.str_count;
        p->str_chars = g_arena_stat.str_chars;
    }
    if (trace) {
        fprintf(stderr, "[arena] phase %02d %-16s used=%.2fMB (+%.2fMB) cap=%.2fMB blocks=%d dt=%llums total=%llums\n",
                g_arena_stat.phase_n, name ? name : "(phase)",
                used / 1048576.0, delta / 1048576.0, cap / 1048576.0, blocks,
                dt_tick, now_tick - first_tick);
    }
}

static void arena_stat_print(XTArena* arena) {
    size_t used = 0, cap = 0;
    int blocks = 0;
    arena_stat_totals(arena, &used, &cap, &blocks);
    fprintf(stderr,
            "[arena] summary capacity=%.2fMB used=%.2fMB blocks=%d allocs=%llu requested=%.2fMB objects=%llu object_bytes=%.2fMB\n",
            cap / 1048576.0, used / 1048576.0, blocks,
            g_arena_stat.allocs, g_arena_stat.alloc_bytes / 1048576.0,
            g_arena_stat.objs, g_arena_stat.obj_bytes / 1048576.0);

    if (g_arena_stat.phase_n > 0) {
        fprintf(stderr, "[arena] phases:\n");
        size_t prev = 0;
        unsigned long long prev_str = 0;
        int i;
        for (i = 0; i < g_arena_stat.phase_n; i++) {
            XTArenaPhaseStat* p = &g_arena_stat.phases[i];
            size_t delta = (p->used >= prev) ? (p->used - prev) : 0;
            unsigned long long dstr = (p->str_count >= prev_str) ? (p->str_count - prev_str) : 0;
            fprintf(stderr, "[arena]   #%02d %-16s used=%.2fMB (+%.2fMB) cap=%.2fMB blocks=%d strs=+%llu\n",
                    i + 1, p->name, p->used / 1048576.0, delta / 1048576.0,
                    p->capacity / 1048576.0, p->blocks, dstr);
            prev = p->used;
            prev_str = p->str_count;
        }
    }

    fprintf(stderr, "[arena] types:");
    int any = 0;
    int i;
    for (i = 0; i < XT_ARENA_STAT_TYPES; i++) {
        if (g_arena_stat.type_count[i] == 0) continue;
        fprintf(stderr, " %d(%s)=%llu/%.2fMB", i, arena_stat_type_name(i),
                g_arena_stat.type_count[i], g_arena_stat.type_bytes[i] / 1048576.0);
        any = 1;
    }
    if (!any) fprintf(stderr, " (none)");
    fprintf(stderr, "\n");

    fprintf(stderr, "[arena] sizes:");
    for (i = 0; i < XT_ARENA_STAT_BUCKETS; i++) {
        if (g_arena_stat.bucket_count[i] == 0) continue;
        fprintf(stderr, " %s=%llu/%.2fMB", g_arena_bucket_names[i],
                g_arena_stat.bucket_count[i], g_arena_stat.bucket_bytes[i] / 1048576.0);
    }
    fprintf(stderr, "\n");

    fprintf(stderr, "[arena] top:");
    for (i = 0; i < g_arena_stat.top_n; i++) {
        fprintf(stderr, " %.3fMB x%llu", g_arena_stat.top_size[i] / 1048576.0,
                g_arena_stat.top_count[i]);
    }
    fprintf(stderr, "\n");

    fprintf(stderr,
            "[arena] strings: count=%llu chars=%.2fMB (new=%llu/%.2fMB concat=%llu/%.2fMB concat_empty_l=%llu/%llu concat_empty_r=%llu/%llu)\n",
            g_arena_stat.str_count, g_arena_stat.str_chars / 1048576.0,
            g_arena_stat.str_new_count, g_arena_stat.str_new_chars / 1048576.0,
            g_arena_stat.str_concat_count, g_arena_stat.str_concat_chars / 1048576.0,
            g_arena_stat.str_concat_empty_left, (unsigned long long)g_arena_stat.str_concat_empty_left_chars,
            g_arena_stat.str_concat_empty_right, (unsigned long long)g_arena_stat.str_concat_empty_right_chars);
    fprintf(stderr, "[arena] literal_cache: calls=%llu creates=%llu hits=%llu\n",
            g_arena_stat.lit_calls, g_arena_stat.lit_creates, g_arena_stat.lit_hits);
    fprintf(stderr,
            "[heap] dict: new=%llu inst=%llu grow=%llu entries_add=%llu entries_remove=%llu entries_free=%llu dict_free=%llu "
            "bucket_live=%.2fMB bucket_peak=%.2fMB entry_live=%.2fMB entry_peak=%.2fMB entry_size=%zu\n",
            g_arena_stat.heap_dict_new, g_arena_stat.heap_inst_new, g_arena_stat.heap_dict_grow,
            g_arena_stat.heap_entry_add, g_arena_stat.heap_entry_remove, g_arena_stat.heap_entry_free,
            g_arena_stat.heap_dict_free,
            g_arena_stat.heap_bucket_live / 1048576.0, g_arena_stat.heap_bucket_peak / 1048576.0,
            g_arena_stat.heap_entry_live / 1048576.0, g_arena_stat.heap_entry_peak / 1048576.0,
            sizeof(XTDictEntry));
    fprintf(stderr, "[heap] dict_caps:");
    for (i = 0; i < XT_HEAP_DICT_CAP_BUCKETS; i++) {
        if (g_arena_stat.heap_cap_count[i] == 0) continue;
        fprintf(stderr, " %s=%llu/%.2fMB", g_heap_dict_cap_names[i],
                g_arena_stat.heap_cap_count[i], g_arena_stat.heap_cap_bytes[i] / 1048576.0);
    }
    fprintf(stderr, "\n[heap] dict_sizes:");
    for (i = 0; i < XT_HEAP_DICT_SIZE_BUCKETS; i++) {
        if (g_arena_stat.heap_size_count[i] == 0) continue;
        fprintf(stderr, " %s=%llu", g_heap_dict_size_names[i], g_arena_stat.heap_size_count[i]);
    }
    fprintf(stderr, "\n[heap] dict_snap: begin=%llu rollback=%llu records=%llu undo=%llu log_peak=%.2fMB log_cap=%.2fMB\n",
            g_arena_stat.heap_snap_begin, g_arena_stat.heap_snap_rollback,
            g_arena_stat.heap_snap_records, g_arena_stat.heap_snap_undo,
            g_arena_stat.heap_snap_log_peak / 1048576.0, g_arena_stat.heap_snap_log_cap / 1048576.0);
    fprintf(stderr, "\n");
    fprintf(stderr, "[arena] string_lens:");
    for (i = 0; i < XT_ARENA_STAT_STR_BUCKETS; i++) {
        if (g_arena_stat.str_len_count[i] == 0) continue;
        fprintf(stderr, " %s=%llu/%.2fMB", g_arena_str_bucket_names[i],
                g_arena_stat.str_len_count[i], g_arena_stat.str_len_chars[i] / 1048576.0);
    }
    fprintf(stderr, "\n");

    // 内容抽样 Top 12:new / concat 分开统计
    typedef struct { unsigned long long count; size_t len; char sample[XT_ARENA_STAT_STR_SAMPLE + 1]; } TopStr;
    int kind;
    for (kind = 0; kind < 2; kind++) {
        TopStr tops[12];
        memset(tops, 0, sizeof(tops));
        for (i = 0; i < XT_ARENA_STAT_STR_SLOTS; i++) {
            XTArenaStrSlot* s = &g_arena_stat.str_slots[kind][i];
            if (s->count == 0) continue;
            int j;
            for (j = 0; j < 12; j++) {
                if (s->count > tops[j].count) {
                    int k;
                    for (k = 11; k > j; k--) tops[k] = tops[k - 1];
                    tops[j].count = s->count;
                    tops[j].len = s->len;
                    memcpy(tops[j].sample, s->sample, sizeof(tops[j].sample));
                    break;
                }
            }
        }
        fprintf(stderr, "[arena] top_%s_strings (sampled 1/%d):",
                kind ? "concat" : "new", XT_ARENA_STAT_STR_STEP);
        for (i = 0; i < 12; i++) {
            if (tops[i].count == 0) continue;
            char clean[XT_ARENA_STAT_STR_SAMPLE + 1];
            int k;
            for (k = 0; k < XT_ARENA_STAT_STR_SAMPLE; k++) {
                unsigned char c = (unsigned char)tops[i].sample[k];
                if (c == 0) break;
                // 保留 UTF-8 多字节(>=128),控制字符替换为 '.'
                clean[k] = (c >= 32 && c != 127) ? (char)c : '.';
            }
            clean[k] = '\0';
            fprintf(stderr, " \"%s\"(len=%llu,x~%llu)", clean,
                    (unsigned long long)tops[i].len,
                    tops[i].count * (unsigned long long)XT_ARENA_STAT_STR_STEP);
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
}

void xt_arena_mark(XTValue phase_val) {
    arena_stat_init();
    if (!g_arena_stat.enabled) return;
    const char* name = "(phase)";
    if (XT_IS_REAL_PTR(phase_val) &&
        ((XTObject*)phase_val)->magic == XT_MAGIC &&
        ((XTObject*)phase_val)->type_id == XT_TYPE_STRING) {
        XTString* s = (XTString*)phase_val;
        if (s->data && s->data[0]) name = s->data;
    }
    arena_stat_emit_mark(name, g_arena_stat.trace);
}

// --- 内存管理：Arena 区域分配器实现 ---

/**
 * @brief 创建新内存区域(C 内部入口,按原始字节数)
 */
XTArena* xt_arena_new_raw(size_t size) {
    arena_stat_init();
    XTArena* arena = (XTArena*)malloc(sizeof(XTArena));
    if (!arena) return NULL;
    
    // 初始化对象头，设为长生不老，防止在使用期间被 ARC 误杀
    atomic_init(&arena->header.ref_count, XT_REF_COUNT_IMMORTAL);
    arena->header.type_id = XT_TYPE_ARENA;
    arena->header.magic = XT_MAGIC;

    arena->buffer = (char*)calloc(1, size);
    if (!arena->buffer) { free(arena); return NULL; }
    arena->size = size;
    arena->offset = 0;
    arena->next = NULL;
    return arena;
}

/**
 * @brief 创建新内存区域(FFI 入口)
 *
 * 玄铁 `外 函` 的整参数统一以 XTValue 标记值 ((n << 1) | 1) 传入(参见 NUI/HTTP 桥的
 * XT_TO_INT);早期实现把 xt_arena_new 当原始 size_t 接收,导致
 * `xt_arena_new(1073741824)` 实际收到 2147483649 字节,申请 1GB 实分配约 2GB。
 * 这里按标记整解码;C 内部创建/扩容请用 xt_arena_new_raw()。
 */
XTArena* xt_arena_new(XTValue size_val) {
    int64_t bytes = XT_TO_INT(size_val);
    if (bytes < 0) return NULL;
    return xt_arena_new_raw((size_t)bytes);
}

/**
 * @brief 诊断/测试:返回当前头块容量(标记整 XTValue)
 */
XTValue xt_arena_capacity(XTArena* arena) {
    if (!arena) return XT_FROM_INT(0);
    return XT_FROM_INT((int64_t)arena->size);
}

/**
 * @brief 在当前 Arena 分配原始内存 (8字节对齐)
 */
void* xt_arena_alloc_raw(size_t size) {
    if (!g_current_arena) return malloc(size);
    
    // 对齐到 8 字节，确保现代 CPU 访问效率及兼容性
    size = (size + 7) & ~7;
    arena_stat_note_alloc(size);
    
    // 如果当前块空间不足，自动开辟新块并挂载到链表
    if (g_current_arena->offset + size > g_current_arena->size) {
        // 增长粒度 32MB(原 100MB):Arena 不复制旧数据,只增挂新块;
        // 较小粒度可减少中等编译/自举尾部的未用容量,块数增多但元数据开销很小。
        size_t next_size = (size > 32 * 1024 * 1024) ? size : 32 * 1024 * 1024;
        XTArena* new_block = xt_arena_new_raw(next_size);
        if (!new_block) { fprintf(stderr, "Fatal error: out of memory (Arena raw expand)\n"); exit(1); }
        
    // 关键修复：为了保持用户持有的 arena 句柄（池）始终有效且能销毁整个链表，
        // 我们将当前块的内容“推”到新块中，而让 g_current_arena 始终作为活跃的“头部”。
        
        // 交换 buffer 和元数据 (跳过 header，保持 g_current_arena 的 header 状态)
        char* old_buffer = g_current_arena->buffer;
        size_t old_size = g_current_arena->size;
        size_t old_offset = g_current_arena->offset;
        
        g_current_arena->buffer = new_block->buffer;
        g_current_arena->size = new_block->size;
        g_current_arena->offset = 0;
        
        new_block->buffer = old_buffer;
        new_block->size = old_size;
        new_block->offset = old_offset;
        
        // 将旧块挂载到活跃块（头部）之后
        new_block->next = g_current_arena->next;
        g_current_arena->next = new_block;
    }
    
    void* ptr = g_current_arena->buffer + g_current_arena->offset;
    g_current_arena->offset += size;
    return ptr;
}

/**
 * @brief 在 Arena 中分配对象，并将引用计数设为长生不老 (IMMORTAL)
 */
void* xt_arena_alloc(size_t size, uint32_t type_id) {
    void* ptr = xt_arena_alloc_raw(size);
    arena_stat_note_obj(size, type_id);
    XTObject* obj = (XTObject*)ptr;
    // 使用特殊计数值，使 xt_release 跳过释放逻辑
    atomic_init(&obj->ref_count, XT_REF_COUNT_IMMORTAL); 
    obj->type_id = type_id;
    obj->magic = XT_MAGIC;
    return ptr;
}

/**
 * @brief 激活一个 Arena 为全局分配上下文
 */
XTValue xt_arena_use(XTArena* arena) {
    g_current_arena = arena;
    return XT_NULL;
}

XTArena* xt_arena_disable(void) {
    XTArena* old = g_current_arena;
    g_current_arena = NULL;
    return old;
}

void xt_arena_restore(XTArena* arena) {
    g_current_arena = arena;
}

/**
 * @brief 销毁 Arena 及其所有关联内存
 *
 * 此函数解绑 Arena 并释放扩容链节点，但不会立即释放首节点 buffer。
 * 首节点 buffer 的释放延迟到 Arena 壳子被 ARC 回收时（xt_free_obj）。
 * 这样可保证在 buffer 被释放前，所有引用 Arena 内对象的局部变量
 * 都已通过 ARC 扫描（看到 IMMORTAL 后安全跳过）。
 */
XTValue xt_arena_destroy(XTArena* arena) {
    if (!arena) return XT_NULL;
    arena_stat_init();
    if (g_arena_stat.enabled) arena_stat_print(arena);
    if (g_arena_char_owner == arena) g_arena_char_owner = NULL;
    
    // 如果销毁的是当前正在使用的 Arena，先解除绑定
    // 此后新分配将回退到 malloc
    if (g_current_arena == arena) {
        g_current_arena = NULL;
    }

    // 释放扩容链节点（这些是内部链表节点，不被玄铁变量引用，可安全释放）
    XTArena* curr = arena->next;
    while (curr) {
        XTArena* next = curr->next;
        if (curr->buffer) {
            free(curr->buffer);
            curr->buffer = NULL;
        }
        free(curr);
        curr = next;
    }
    arena->next = NULL;

    // 首节点 buffer 不释放——等待 ARC 在作用域结束时回收 Arena 壳子时一并释放
    // 降级：将 ref_count 从 IMMORTAL 改为 2，预留一次给编译器的调用后 release
    // 作用域退出时最后一次 release 才会触发 xt_free_obj 释放 buffer
    atomic_store(&arena->header.ref_count, 2);

    return XT_NULL;
}

/**
 * @brief 核心内存分配入口
 * 
 * 所有堆对象均需通过此函数创建。它会自动识别当前是否处于 Arena 模式。
 */
void* xt_malloc(size_t size, uint32_t type_id) {
    XTObject* obj;
    if (g_current_arena) {
        obj = (XTObject*)xt_arena_alloc(size, type_id);
    } else {
        obj = (XTObject*)malloc(size);
        if (obj) {
            atomic_init(&obj->ref_count, 1);
            obj->type_id = type_id;
        }
    }
    if (obj) {
        obj->magic = XT_MAGIC;
    } else {
        fprintf(stderr, "Fatal error: out of memory (xt_malloc)\n");
        exit(1);
    }
    return (void*)obj;
}

// ===== 运行时错误定位(#110)与硬错误可捕(#113) =====
//
// 位置:由编译器在错误守卫点(cold path)调用 xt_error_set_file / xt_error_set_loc 写入,
// 不在每条语句上付运行时开销。硬错误诊断统一打印「运行时错误 [文件:行:列]: ...」;
// 位置缺失时退化为旧格式「运行时错误: ...」(运行库内部调用、合成节点等无位置场景)。
//
// 可捕:#113 要求成员/索引/方法这类硬错误在 尝试 块内可被 捕捉。
//   · 编译器在守卫点查本函数的 尝试 块栈:
//       - 在 尝试 块内 → 调用同名 handler;handler 见 xt_exc_active() 为真时只
//         xt_exc_raise(消息,消息内嵌位置)并返回,编译器随后 br 到捕捉块;
//       - 不在 尝试 块内 → 调用 *_hard 变体,一律诊断 + exit(1)。此时即便调用栈上
//         有别人的活动 尝试 也不返回——返回后本表达式已无有效值可用,继续执行不安全。
//   · 硬错误 handler 的「活动尝试块内 raise + 返回」语义同时与 GSC 产物兼容:
//     GSC 在 call 之后本就生成 br 到合并块(取 空),由调用方语句级轮询截走。
//
// 线程局部:位置与异常消息缓冲区按线程各自记录,多线程不串扰。

#if defined(_MSC_VER)
static __declspec(thread) char xt_rt_err_file[512];
static __declspec(thread) int xt_rt_err_line = 0;
static __declspec(thread) int xt_rt_err_col = 0;
static __declspec(thread) char xt_rt_exc_buf[768];
#else
static __thread char xt_rt_err_file[512];
static __thread int xt_rt_err_line = 0;
static __thread int xt_rt_err_col = 0;
static __thread char xt_rt_exc_buf[768];
#endif

/* 编译器错误守卫点写入源文件路径(NULL/空串 = 未知,清空) */
void xt_error_set_file(const char* file) {
    if (file && file[0]) {
        snprintf(xt_rt_err_file, sizeof(xt_rt_err_file), "%s", file);
    } else {
        xt_rt_err_file[0] = '\0';
    }
}

/* 编译器错误守卫点写入行列(行<=0 视为未知) */
void xt_error_set_loc(int32_t line, int32_t col) {
    xt_rt_err_line = (line > 0) ? (int)line : 0;
    xt_rt_err_col = (col > 0) ? (int)col : 0;
}

/* 清空位置:尝试入口/捕捉入口调用,防上一次错误的位置残留污染后续异常消息 */
static void xt_error_clear_site(void) {
    xt_rt_err_file[0] = '\0';
    xt_rt_err_line = 0;
    xt_rt_err_col = 0;
}

/* 统一诊断前缀(失败分支专用,无热路径开销) */
static void xt_error_prefix(void) {
    if (xt_rt_err_line > 0 && xt_rt_err_file[0]) {
        fprintf(stderr, "运行时错误 [%s:%d:%d]: ", xt_rt_err_file, xt_rt_err_line, xt_rt_err_col);
    } else if (xt_rt_err_line > 0) {
        fprintf(stderr, "运行时错误 [行:%d, 列:%d]: ", xt_rt_err_line, xt_rt_err_col);
    } else {
        fprintf(stderr, "运行时错误: ");
    }
}

/* 位置串 "[文件:行:列] "(供可捕异常消息内嵌);无位置时返回空串 */
static const char* xt_error_site_prefix(char* buf, size_t cap) {
    if (xt_rt_err_line > 0 && xt_rt_err_file[0]) {
        snprintf(buf, cap, "[%s:%d:%d] ", xt_rt_err_file, xt_rt_err_line, xt_rt_err_col);
        return buf;
    }
    buf[0] = '\0';
    return buf;
}

/* 活动尝试块内:把消息(内嵌位置)转为可捕异常并返回 1;否则不动作返回 0 */
static int xt_exc_raise_site(const char* msg) {
    char _site[600];
    if (!xt_exc_active()) return 0;
    xt_error_site_prefix(_site, sizeof(_site));
    snprintf(xt_rt_exc_buf, sizeof(xt_rt_exc_buf), "%s%s", _site, msg);
    xt_exc_raise(xt_rt_exc_buf);
    return 1;
}

/* 成员名值 → 可打印名字(非字符串标记值退化为 "?") */
static const char* xt_err_name_of(XTValue name_val) {
    if (xt_is_real_ptr(name_val)) {
        XTString* s = (XTString*)name_val;
        if (s->data) return s->data;
    }
    return "?";
}

// 成员缺失诊断:对非对象值(整数/布尔/空等标记值)访问成员。
// 原行为:直接 inttoptr 解引用标记整数 → Segfault。
// 活动尝试块内:可捕异常(消息含成员名),由编译器守卫点分支到 捕捉 块。
// 注解返回类型为 整/布尔/小数 的函数返回了 空:这是函数契约违反,
// 不能静默把 tagged 空(0) 当整数 0 交给调用方。按「宁可报错也不静默」硬退出。
void xt_empty_return_error(XTValue func_name_val) {
    const char* name = "?";
    if (xt_is_real_ptr(func_name_val)) {
        XTString* s = (XTString*)func_name_val;
        if (s->data) name = s->data;
    }
    xt_error_prefix();
    fprintf(stderr, "函数 '%s' 注解了数值返回类型,但实际返回了 空\n", name);
    fprintf(stderr, "  提示: 该函数的所有返回路径都必须给出数值;无结果请去掉返回注解,或在尝试表达式末尾显式 产出 默认值。\n");
    exit(1);
}

void xt_member_missing(XTValue name_val) {
    const char* name = xt_err_name_of(name_val);
    if (xt_exc_active()) {
        char _m[256];
        snprintf(_m, sizeof(_m), "对非对象值(整数/布尔/空)访问成员 '%s'", name);
        (void)xt_exc_raise_site(_m);
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "对非对象值(整数/布尔/空)访问成员 '%s'\n", name);
    fprintf(stderr, "  提示: 成员访问(如 .成功/.值/.长度)只对对象有效;请先用类型检查或 结果 判定保护。\n");
    exit(1);
}

// 永不返回变体:不在本函数 尝试 块内的守卫点使用(见文件头说明)
void xt_member_missing_hard(XTValue name_val) {
    const char* name = xt_err_name_of(name_val);
    xt_error_prefix();
    fprintf(stderr, "对非对象值(整数/布尔/空)访问成员 '%s'\n", name);
    fprintf(stderr, "  提示: 成员访问(如 .成功/.值/.长度)只对对象有效;请先用类型检查或 结果 判定保护。\n");
    exit(1);
}

// 未知成员诊断:对象类型不支持该成员(非字典/实例/结果/Socket 的动态成员访问)。
// 原行为:对任意对象静默返 空,拼写错误/类型误用被吞掉(违「宁可报错」原则)。
void xt_member_unknown(XTValue name_val) {
    const char* name = xt_err_name_of(name_val);
    if (xt_exc_active()) {
        char _m[256];
        snprintf(_m, sizeof(_m), "该值没有成员 '%s'", name);
        (void)xt_exc_raise_site(_m);
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "该值没有成员 '%s'(仅字典/型实例/结果/Socket 支持动态成员访问)\n", name);
    fprintf(stderr, "  提示: 请检查成员名拼写;字符串/数组等内建类型的成员以官方手册为准。\n");
    exit(1);
}

void xt_member_unknown_hard(XTValue name_val) {
    const char* name = xt_err_name_of(name_val);
    xt_error_prefix();
    fprintf(stderr, "该值没有成员 '%s'(仅字典/型实例/结果/Socket 支持动态成员访问)\n", name);
    fprintf(stderr, "  提示: 请检查成员名拼写;字符串/数组等内建类型的成员以官方手册为准。\n");
    exit(1);
}

// 索引非对象诊断:对标记值(整数/布尔/空)做索引([])会解引用野指针(Segfault)。
// 原行为:直接读取垃圾地址的类型字段 → Segfault,无任何可诊断信息。
void xt_index_bad(XTValue val) {
    (void)val;
    if (xt_exc_active()) {
        (void)xt_exc_raise_site("对非对象值(整数/布尔/空)进行索引访问");
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "对非对象值(整数/布尔/空)进行索引访问\n");
    fprintf(stderr, "  提示: 索引([])只对字典/数组/字符串有效;请确认该值不是 空 或数字,必要时先用 结果 判定保护。\n");
    exit(1);
}

void xt_index_bad_hard(XTValue val) {
    (void)val;
    xt_error_prefix();
    fprintf(stderr, "对非对象值(整数/布尔/空)进行索引访问\n");
    fprintf(stderr, "  提示: 索引([])只对字典/数组/字符串有效;请确认该值不是 空 或数字,必要时先用 结果 判定保护。\n");
    exit(1);
}

// 小数数组静态快路径的形态守卫失败:值不是 小数数组(空/普通数组/其它对象)。
// 静态注解已承诺形态,走到这里说明运行时值违反了类型约定,必须显式报错而非按错布局读内存。
void xt_f64array_bad_hard(void) {
    xt_error_prefix();
    fprintf(stderr, "运行时错误: 值不是 小数数组,不能按连续 double 缓冲访问\n");
    fprintf(stderr, "  提示: `小数数组` 只能由 `设 名: 小数数组 = []` 创建;普通数组请声明为 数组。\n");
    exit(1);
}

// 负索引诊断(issue #126):数组/字符串取 [-1] 原本静默返回 空,把编程错误伪装成"没取到"。
// 负索引没有语义支持(不是倒数),按「宁可报错,也不静默」处理;越界正向索引仍返回 空
// (那是可判定的运行时状态,调用方可用 长度 判定)。
// 活动尝试块内转为可捕异常并返回:调用方(xt_array_get/set/remove、xt_string_get_char)在
// 负索引下本就只会走安全收尾(返回 空/空串),语句级轮询随即截走。
void xt_index_negative(int64_t index) {
    if (xt_exc_active()) {
        char _m[128];
        snprintf(_m, sizeof(_m), "索引不能为负:%lld", (long long)index);
        (void)xt_exc_raise_site(_m);
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "索引不能为负:%lld\n", (long long)index);
    fprintf(stderr, "  提示: 数组/字符串下标从 0 开始;取最后一个元素请用 长度-1,负索引不是倒数语义。\n");
    exit(1);
}

// 方法缺失诊断:动态分派查无此方法时显式报错(遵循「明确的编程错误宁可报错也不静默」)。
// 原行为:对空指针解引用 → Segfault,无任何可诊断信息。
void xt_method_missing(XTValue name_val) {
    const char* name = xt_err_name_of(name_val);
    if (xt_exc_active()) {
        char _m[256];
        snprintf(_m, sizeof(_m), "调用了对象不存在的方法 '%s'", name);
        (void)xt_exc_raise_site(_m);
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "调用了对象不存在的方法: '%s'\n", name);
    fprintf(stderr, "  提示: 请检查方法名拼写;字符串/数组/字典方法名以官方手册为准(注意部分方法带问号后缀,如 包含?/存在?)。\n");
    exit(1);
}

void xt_method_missing_hard(XTValue name_val) {
    const char* name = xt_err_name_of(name_val);
    xt_error_prefix();
    fprintf(stderr, "调用了对象不存在的方法: '%s'\n", name);
    fprintf(stderr, "  提示: 请检查方法名拼写;字符串/数组/字典方法名以官方手册为准(注意部分方法带问号后缀,如 包含?/存在?)。\n");
    exit(1);
}

static inline void xt_check_obj(void* val) {
    if (!xt_is_real_ptr((XTValue)val)) return;
    XTObject* obj = (XTObject*)val;
    if (obj->magic != XT_MAGIC) {
        fprintf(stderr, "运行时错误: 检测到堆损坏或非法指针访问 (Addr=%p Type=%08x Magic=%08x)\n", val, obj->type_id, obj->magic);
        fprintf(stderr, "  值低8字节(hex): ");
        for (int di = 0; di < 32 && di < (int)sizeof(XTObject); di++) {
            fprintf(stderr, "%02x ", ((unsigned char*)val)[di]);
        }
        fprintf(stderr, "\n");
        // Windows 栈回溯（原始地址）
        #ifdef _WIN32
        {
            void* stack[16];
            unsigned short frames = CaptureStackBackTrace(0, 16, stack, NULL);
            fprintf(stderr, "  栈回溯 (%u 帧):\n", frames);
            for (unsigned short fi = 0; fi < frames; fi++) {
                fprintf(stderr, "    [%u] %p\n", fi, stack[fi]);
            }
        }
        #endif
        exit(-1);
    }
}

// 字典条目分配: Arena 字典直接在 Arena 里分配(无 malloc 头/碎片;条目随 Arena 整体回收),
// 普通 ARC 字典仍走 malloc/free。字典对象本身是否 IMMORTAL 决定条目归属。
static XTDictEntry* dict_entry_alloc(XTDict* dict) {
    if (atomic_load(&dict->header.ref_count) >= XT_REF_COUNT_IMMORTAL) {
        return (XTDictEntry*)xt_arena_alloc_raw(sizeof(XTDictEntry));
    }
    return (XTDictEntry*)malloc(sizeof(XTDictEntry));
}

static void dict_entry_free(XTDict* dict, XTDictEntry* entry) {
    if (!entry) return;
    if (atomic_load(&dict->header.ref_count) >= XT_REF_COUNT_IMMORTAL) return;
    free(entry);
}

// 字典桶数组:Arena 字典也放进 Arena(与条目同生命周期,免 30 万次 calloc 与堆头);
// 自举优化后字典增长仅约 3800 次,旧桶留在 Arena 的浪费 <1MB。普通 ARC 仍 calloc/free。
static XTDictEntry** dict_buckets_alloc(XTDict* dict, size_t cap) {
    if (atomic_load(&dict->header.ref_count) >= XT_REF_COUNT_IMMORTAL) {
        size_t bytes = cap * sizeof(XTDictEntry*);
        XTDictEntry** b = (XTDictEntry**)xt_arena_alloc_raw(bytes);
        memset(b, 0, bytes);
        return b;
    }
    return (XTDictEntry**)calloc(cap, sizeof(XTDictEntry*));
}

static void dict_buckets_free(XTDict* dict, XTDictEntry** buckets) {
    if (!buckets) return;
    if (atomic_load(&dict->header.ref_count) >= XT_REF_COUNT_IMMORTAL) return;
    free(buckets);
}

/**
 * @brief 注册弱引用槽位
 *
 * 将 slot_addr 注册为指向 obj 的弱引用。当 obj 被释放时，*slot_addr 会被置为 XT_NULL。
 */
void xt_weak_init(XTValue* slot_addr, XTValue obj_val) {
    if (!xt_is_real_ptr(obj_val) || obj_val == XT_NULL) return;
    XTObject* obj = (XTObject*)obj_val;
    XTWeakSlot* ws = (XTWeakSlot*)malloc(sizeof(XTWeakSlot));
    if (!ws) return;
    ws->obj = (void*)obj;
    ws->slot_addr = slot_addr;
    WEAK_LOCK();
    ws->next = g_weak_slots;
    g_weak_slots = ws;
    WEAK_UNLOCK();
}

/**
 * @brief 字典弱引用赋值：存值但不 retain，不 release 旧值
 */
void xt_dict_set_weak(XTValue dict_val, XTValue key, XTValue value) {
    if (!XT_IS_REAL_PTR(dict_val)) return;
    XTObject* obj = (XTObject*)dict_val;
    if (obj->type_id != XT_TYPE_DICT && obj->type_id != XT_TYPE_INSTANCE) return;
    XTDict* dict = (XTDict*)dict_val;

    uint64_t hash = xt_hash_value(key);
    size_t idx = hash % dict->capacity;

    XTDictEntry* entry = dict->buckets[idx];
    while (entry) {
        if (xt_eq(entry->key, key)) {
            dict_snap_record(dict, entry->key, 1, entry->value);
            entry->value = value;  // 不 release 旧值，不 retain 新值
            return;
        }
        entry = entry->next;
    }

    // 与 xt_dict_set 同规:负载因子 > 0.75 触发倍增扩容
    if ((dict->size + 1) * 4 > dict->capacity * 3) {
        xt_dict_grow(dict);
        idx = hash % dict->capacity;
    }

    // 新建条目
    dict_snap_record(dict, key, 0, XT_NULL);
    XTDictEntry* new_entry = dict_entry_alloc(dict);
    if (!new_entry) return;
    new_entry->key = key; new_entry->value = value;
    new_entry->next = dict->buckets[idx];
    dict->buckets[idx] = new_entry;
    size_t _weak_old_size = dict->size;
    dict->size++;
    heap_stat_entry_add(_weak_old_size, dict->size);
    xt_retain(key);   // 键仍然 retain
    // 值不 retain——弱引用核心语义
}

/**
 * @brief 注册字典弱引用槽位
 */
void xt_dict_weak_init(XTValue dict_val, XTValue key, XTValue obj_val) {
    if (!xt_is_real_ptr(obj_val) || obj_val == XT_NULL) return;
    XTObject* obj = (XTObject*)obj_val;
    XTWeakSlot* ws = (XTWeakSlot*)malloc(sizeof(XTWeakSlot));
    if (!ws) return;
    ws->obj = (void*)obj;
    ws->slot_addr = NULL;
    ws->dict_val = dict_val;
    ws->dict_key = key;
    xt_retain(key);
    WEAK_LOCK();
    ws->next = g_weak_slots;
    g_weak_slots = ws;
    WEAK_UNLOCK();
}

/**
 * @brief 清空指向特定对象的所有弱引用槽位
 */
static void xt_weak_clear(XTObject* obj) {
    XTWeakSlot** p = &g_weak_slots;
    while (*p) {
        XTWeakSlot* ws = *p;
        if (ws->obj == (void*)obj) {
            if (ws->slot_addr) {
                if (*ws->slot_addr == (XTValue)obj) { *ws->slot_addr = XT_NULL; }
            } else {
                xt_dict_set_weak(ws->dict_val, ws->dict_key, XT_NULL);
                xt_release(ws->dict_key);
            }
            *p = ws->next;
            free(ws);
        } else {
            p = &ws->next;
        }
    }
}

/**
 * @brief 深度递归释放对象
 *
 * 只有当引用计数降为 0 且非 Arena 对象时才会被调用。
 */
static void xt_free_obj(XTObject* obj) {
    if (!obj) return;


    // 安全检查：绝对不释放长生不老对象
    if (atomic_load(&obj->ref_count) >= XT_REF_COUNT_IMMORTAL) return;

    // 清空所有指向此对象的弱引用槽位
    xt_weak_clear(obj);

    switch (obj->type_id) {
        case XT_TYPE_STRING: {
            XTString* s = (XTString*)obj;
            // 如果数据区不在 Arena 中，则需要手动释放
            if (s->data && !s->data_in_arena) free(s->data);
            break;
        }
        case XT_TYPE_ARRAY: {
            XTArray* arr = (XTArray*)obj;
            if (arr->elem_kind == XT_ARRAY_KIND_F64) {
                // 小数数组元素是裸 double,不持有引用;只回收缓冲本身
                if (arr->f64_data && !arr->elements_in_arena) free(arr->f64_data);
                break;
            }
            // 数组销毁时，需要 release 内部所有元素
            for (size_t i = 0; i < arr->length; i++) {
                xt_release((XTValue)arr->elements[i]);
            }
            if (arr->elements) free(arr->elements);
            break;
        }
        case XT_TYPE_DICT: {
            XTDict* dict = (XTDict*)obj;
            size_t _dict_cap = dict->capacity;
            size_t _dict_size = dict->size;
            // 字典销毁时，遍历所有桶并释放键值对
            for (size_t i = 0; i < dict->capacity; i++) {
                XTDictEntry* entry = dict->buckets[i];
                while (entry) {
                    XTDictEntry* next = entry->next;
                    xt_release(entry->key);
                    xt_release(entry->value);
                    dict_entry_free(dict, entry);
                    heap_stat_entry_free();
                    entry = next;
                }
            }
            if (dict->buckets) dict_buckets_free(dict, dict->buckets);
            heap_stat_dict_free(_dict_cap, _dict_size);
            break;
        }
        case XT_TYPE_INSTANCE: {
            XTInstance* inst = (XTInstance*)obj;
            size_t _inst_cap = inst->capacity;
            size_t _inst_size = inst->size;
            // 释放所有动态属性
            for (size_t i = 0; i < inst->capacity; i++) {
                XTDictEntry* entry = inst->buckets[i];
                while (entry) {
                    xt_release(entry->key);
                    xt_release(entry->value);
                    XTDictEntry* next = entry->next;
                    dict_entry_free((XTDict*)inst, entry);
                    heap_stat_entry_free();
                    entry = next;
                }
            }
            if (inst->buckets) dict_buckets_free((XTDict*)inst, inst->buckets);
            heap_stat_dict_free(_inst_cap, _inst_size);
            break;
        }
        case XT_TYPE_RESULT: {
            XTResult* res = (XTResult*)obj;
            if (res->value) xt_release((XTValue)res->value);
            if (res->error) xt_release((XTValue)res->error);
            break;
        }
        case XT_TYPE_CHANNEL: {
            XTChannel* chan = (XTChannel*)obj;
            XT_CHAN_MUTEX_DESTROY(&chan->mu);
            XT_CHAN_COND_DESTROY(&chan->recv_cv);
            XT_CHAN_COND_DESTROY(&chan->send_cv);
            if (chan->buffer) {
                for (size_t i = 0; i < chan->size; i++) {
                    size_t idx = (chan->head + i) % chan->capacity;
                    xt_release(chan->buffer[idx]);
                }
                free(chan->buffer);
            }
            break;
        }
        case XT_TYPE_SOCKET: {
            XTSocket* s = (XTSocket*)obj;
            xt_net_close_obj(s);
            break;
        }
        case XT_TYPE_FILE: {
            XTFile* f = (XTFile*)obj;
            if (!f->closed && f->fp) { fclose(f->fp); f->fp = NULL; }
            f->closed = 1;
            break;
        }
        case XT_TYPE_PROCESS: {
            XTProcess* process = (XTProcess*)obj;
            XTValue close_result = xt_process_close_input((XTValue)process);
            xt_release(close_result);
            if (!process->waited) {
                XTValue wait_result = xt_process_wait((XTValue)process);
                xt_release(wait_result);
            }
            break;
        }
        case XT_TYPE_HANDLE: {
            XTHandle* h = (XTHandle*)obj;
            if (h->dtor && h->payload) { h->dtor(h->payload); h->payload = NULL; }
            break;
        }
        case XT_TYPE_BYTES: {
            XTBytes* bytes = (XTBytes*)obj;
            if (bytes->data && !bytes->header.type_id) { // 简单判断是否在 arena
                // 注意：这里需要更精确的 arena 判断，目前暂按 data_in_arena 逻辑
            }
            // 已经在 bytes_new 中处理了 data 释放逻辑 (通过 malloc/arena)
            // 如果不是 arena 分配，需要 free
            if (bytes->data) {
                // 目前 bytes 结构体没有 data_in_arena 标志，暂通过 ref_count 判断
                if (atomic_load(&bytes->header.ref_count) < XT_REF_COUNT_IMMORTAL) {
                    free(bytes->data);
                }
            }
            break;
        }
        case XT_TYPE_BYTES_VIEW: {
            XTBytesView* view = (XTBytesView*)obj;
            if (view->source) xt_release((XTValue)view->source);
            break;
        }
        case XT_TYPE_TASK: {
            XTTask* task = (XTTask*)obj;
            if (task->result != XT_NULL) xt_release(task->result);
            break;
        }
        case XT_TYPE_FUNCTION:
            // 函数对象（Lambda）目前仅持有纯指针，无额外堆成员
            break;
        case XT_TYPE_ARENA: {
            XTArena* arena = (XTArena*)obj;
            // 当 ARC 回收 Arena 时，释放其所有的 buffer 内存
            XTArena* curr = arena->next;
            while (curr) {
                XTArena* next = curr->next;
                if (curr->buffer) free(curr->buffer);
                free(curr);
                curr = next;
            }
            if (arena->buffer) free(arena->buffer);
            break;
        }
        default:
            break;
    }
    
    free(obj); // 释放结构体本身
}

/**
 * @brief 判断是否为真实的堆指针
 * 
 * 排除：1.标记整数(LSB=1) 2.空值(0) 3.布尔常量(2,4) 4.非法小地址
 */
static int xt_is_real_ptr(XTValue val) {
    // 委托给头文件宏 XT_IS_REAL_PTR（统一逻辑，避免不一致）
    return XT_IS_REAL_PTR(val);
}

/**
 * @brief 参数类型守卫失败:注解标量参数收到非标量值(明确的编程错误,显式退出)
 */
// --- 尝试/捕捉 异常机制(轮询式) ---
// 深度记账 + 挂起标志:尝试块内每条语句后由编译器发射一次 xt_exc_poll 轮询,命中即跳捕捉块。
// 无 setjmp/longjmp(TDM 工具链对包装在运行时函数里的 setjmp 会静默失效/崩溃,实测)。
// 已知取舍:故障语句的值未用即被轮询截走,无资源风险;多线程/异步块内禁用(进程级标志)。
// 无活动尝试块时,故障点保持既有行为(返 0/报错退出),两语义并存。
// 消息约定:可捕异常的消息在 raise 时就把「[文件:行:列] 」嵌进去(#110),捕捉块读到的
// e["消息"] 自带定位;轮询式路径(除零/溢出等)由运行时直接 xt_exc_raise 常量文案,无位置。
// issue #113/#110 后续:异常深度/挂起标志/消息与错误位置都按线程隔离。
// 异步/并行任务在线程池线程上执行;进程级全局会让多个任务的 尝试 互相截走/污染。
#if defined(_MSC_VER)
static __declspec(thread) int xt_exc_depth = 0;
static __declspec(thread) int xt_exc_pending = 0;
static __declspec(thread) const char* xt_exc_msg = NULL;
#else
static __thread int xt_exc_depth = 0;
static __thread int xt_exc_pending = 0;
static __thread const char* xt_exc_msg = NULL;
#endif

int xt_exc_active(void) { return xt_exc_depth > 0; }

/* 尝试入口:深度记账 + 清空上一次错误位置(#110:防残留位置污染后续异常消息) */
void xt_exc_begin(void) { xt_exc_depth++; xt_error_clear_site(); }

/* 尝试块正常出口/捕捉块入口:深度回退 */
void xt_exc_end(void) { if (xt_exc_depth > 0) xt_exc_depth--; }

/* 语句级轮询:本语句内是否有运行时故障被抛出 */
int xt_exc_poll(void) { return xt_exc_pending; }

/* 捕捉块入口清挂起标志(消息保留:捕捉块紧接着要读 xt_exc_message;位置在 raise 时已嵌入消息) */
void xt_exc_clear(void) { xt_exc_pending = 0; }

/* 运行时故障抛异常(调用方须先查 xt_exc_active);仅置标志,由轮询/捕捉块截走 */
void xt_exc_raise(const char* msg) {
    if (xt_exc_depth <= 0) return;
    xt_exc_msg = msg;
    xt_exc_pending = 1;
}

/* 捕捉块读取本次异常消息(装箱字符串对象;位置已由 raise 方嵌入) */
XTValue xt_exc_message(void) {
    return (XTValue)xt_string_new(xt_exc_msg ? xt_exc_msg : "未知异常");
}

void xt_param_type_error(XTValue type_val) {
    const char* t = "?";
    if (xt_is_real_ptr(type_val)) {
        XTString* s = (XTString*)type_val;
        if (s->data) t = s->data;
    }
    // 活动尝试块内:转为可捕捉异常而非直接终止进程(消息内嵌函数定义处位置)
    if (xt_exc_active()) {
        char _m[256];
        snprintf(_m, sizeof(_m), "参数类型不匹配——形参注解为 '%s',但传入的是其他类型", t);
        (void)xt_exc_raise_site(_m);
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "参数类型不匹配——形参注解为 '%s',但传入的是其他类型(如字符串/对象)\n", t);
    fprintf(stderr, "  提示: 请检查调用处实参类型;若确需混用,去掉形参的类型注解或先显式转换(整()/字())。\n");
    exit(1);
}

/**
 * @brief 增加引用计数 (ARC Retain)
 */
// ARC 内存序约定 (Phase 3 安全审计通过):
//   xt_retain:  memory_order_relaxed — 仅需原子递增，无需同步其他内存操作
//   xt_release: memory_order_seq_cst — 若 old_ref==1 将析构对象，
//               seq_cst 保证所有线程对此对象的写在此线程可见
//   IMMORTAL 检查: relaxed — 仅读标志位，非同步点

void xt_retain(XTValue val) {
    if (XT_IS_INT(val)) return;
    if (xt_is_real_ptr(val)) {
        xt_check_obj((void*)val);
        XTObject* obj = (XTObject*)val;
        if (atomic_load_explicit(&obj->ref_count, memory_order_relaxed) >= XT_REF_COUNT_IMMORTAL) return;
        atomic_fetch_add_explicit(&obj->ref_count, 1, memory_order_relaxed);
    }
}

void xt_release(XTValue val) {
    if (XT_IS_INT(val)) return;
    if (xt_is_real_ptr(val)) {
        xt_check_obj((void*)val);
        XTObject* obj = (XTObject*)val;
        if (atomic_load_explicit(&obj->ref_count, memory_order_relaxed) >= XT_REF_COUNT_IMMORTAL) return;

        // seq_cst: 若触发析构，保证所有先前内存操作全局可见
        uint32_t old_ref = atomic_fetch_sub(&obj->ref_count, 1);
        if (old_ref == 1) {
            xt_free_obj(obj);
        }
    }
}

void xt_retain_forever(XTValue val) {
    if (!xt_is_real_ptr(val)) return;
    XTObject* obj = (XTObject*)val;
    atomic_store(&obj->ref_count, XT_REF_COUNT_IMMORTAL);
}

// --- 类型转换核心逻辑 ---

/**
 * @brief 提取 C 风格 64 位有符号整数
 */
int64_t xt_to_int(XTValue val) {
    if (XT_IS_INT(val)) return XT_TO_INT(val);
    if (val == XT_TRUE) return 1;
    if (val == XT_FALSE) return 0;
    if (val == XT_NULL) return 0;
    if (XT_IS_REAL_PTR(val)) {
        XTObject* obj = (XTObject*)val;
        if (obj->type_id == XT_TYPE_INT) return ((XTInt*)val)->value;
        if (obj->type_id == XT_TYPE_FLOAT) return (int64_t)((struct { XTObject h; double v; }*)val)->v;
        if (obj->type_id == XT_TYPE_STRING) return atoll(((XTString*)val)->data); // 字符串自动转整数
    }
    return 0;
}

XTValue xt_convert_to_int(XTValue val) {
    // issue #150/#153:整 的标记编码域只有 ±(2^62-1),超域装箱会静默溢出成负数。
    // 本入口没有 结果 容器可表达失败,按运行时「宁可报错退出」纪律显式诊断后退出。
    int64_t v = xt_to_int(val);
    if (!XT_INT_IN_TAG_RANGE(v)) {
        fprintf(stderr, "[玄铁运行时错误] 整 转换: 整数 %lld 超出 整 可表示域 ±(2^62-1)\n",
                (long long)v);
        exit(1);
    }
    return XT_FROM_INT(v);
}

// 严格整数解析:允许首尾空白,其余必须全为可选符号+数字
static int _xt_parse_int_strict(const char* s, int64_t* out) {
    if (!s || !*s) return 0;
    char* end = NULL;
    long long v = strtoll(s, &end, 10);
    if (end == s) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end != '\0') return 0;
    *out = (int64_t)v;
    return 1;
}
static int _xt_parse_float_strict(const char* s, double* out) {
    if (!s || !*s) return 0;
    char* end = NULL;
    double v = strtod(s, &end);
    if (end == s) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end != '\0') return 0;
    *out = v;
    return 1;
}

// issue #150/#153:整数超域统一失败结果(结果容器版 整()/化() 的失败通路)。
// 契约:整 的可表示域为 ±(2^62-1)(标记编码 v<<1);越界必须显式失败,不得静默 XT_FROM_INT 溢出。
static XTValue _xt_int_range_fail_result(int64_t v) {
    char buf[192];
    snprintf(buf, sizeof(buf),
             "整数 %lld 超出 整 可表示域 ±(2^62-1)(标记编码 v<<1 会溢进符号位)",
             (long long)v);
    return (XTValue)xt_result_new(0, NULL, xt_string_new(buf));
}

// 结果 版类型转换(语义决策 2026-08-09:与解释器一致,失败返回 失败(...))
XTValue xt_convert_to_int_result(XTValue val) {
    if (XT_IS_INT(val)) {
        // 标记整数解码域理论上含 -2^62;契约取对称域 ±(2^62-1),边界外同样显式失败。
        int64_t v = XT_TO_INT(val);
        if (!XT_INT_IN_TAG_RANGE(v)) return _xt_int_range_fail_result(v);
        return (XTValue)xt_result_new(1, (void*)val, NULL);
    }
    if (val == XT_TRUE)  return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(1), NULL);
    if (val == XT_FALSE) return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(0), NULL);
    if (val == XT_NULL)  return (XTValue)xt_result_new(0, NULL, xt_string_new("无法将 空 转换为整数"));
    if (XT_IS_REAL_PTR(val)) {
        XTObject* obj = (XTObject*)val;
        if (obj->type_id == XT_TYPE_INT) {
            int64_t v = ((XTInt*)val)->value;
            if (!XT_INT_IN_TAG_RANGE(v)) return _xt_int_range_fail_result(v);
            return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(v), NULL);
        }
        if (obj->type_id == XT_TYPE_FLOAT) {
            int64_t v = (int64_t)((struct { XTObject h; double v; }*)val)->v;
            if (!XT_INT_IN_TAG_RANGE(v)) return _xt_int_range_fail_result(v);
            return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(v), NULL);
        }
        if (obj->type_id == XT_TYPE_STRING) {
            const char* s = ((XTString*)val)->data;
            int64_t v = 0;
            if (_xt_parse_int_strict(s, &v)) {
                if (!XT_INT_IN_TAG_RANGE(v)) return _xt_int_range_fail_result(v);
                return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(v), NULL);
            }
            char buf[256];
            snprintf(buf, sizeof(buf), "无法将 '%s' 转换为整数", s ? s : "");
            return (XTValue)xt_result_new(0, NULL, xt_string_new(buf));
        }
    }
    return (XTValue)xt_result_new(0, NULL, xt_string_new("该类型无法转换为整数"));
}

XTValue xt_convert_to_float_result(XTValue val) {
    if (XT_IS_INT(val)) return (XTValue)xt_result_new(1, xt_float_new((double)XT_TO_INT(val)), NULL);
    if (val == XT_TRUE)  return (XTValue)xt_result_new(1, xt_float_new(1.0), NULL);
    if (val == XT_FALSE) return (XTValue)xt_result_new(1, xt_float_new(0.0), NULL);
    if (val == XT_NULL)  return (XTValue)xt_result_new(0, NULL, xt_string_new("无法将 空 转换为小数"));
    if (XT_IS_REAL_PTR(val)) {
        XTObject* obj = (XTObject*)val;
        if (obj->type_id == XT_TYPE_INT)   return (XTValue)xt_result_new(1, xt_float_new((double)((XTInt*)val)->value), NULL);
        if (obj->type_id == XT_TYPE_FLOAT) return (XTValue)xt_result_new(1, (void*)val, NULL);
        if (obj->type_id == XT_TYPE_STRING) {
            const char* s = ((XTString*)val)->data;
            double v = 0.0;
            if (_xt_parse_float_strict(s, &v)) return (XTValue)xt_result_new(1, xt_float_new(v), NULL);
            char buf[256];
            snprintf(buf, sizeof(buf), "无法将 '%s' 转换为小数", s ? s : "");
            return (XTValue)xt_result_new(0, NULL, xt_string_new(buf));
        }
    }
    return (XTValue)xt_result_new(0, NULL, xt_string_new("该类型无法转换为小数"));
}

/**
 * @brief 转换为 C 风格 double
 */
XTValue xt_convert_to_float(XTValue val) {
    double d = 0.0;
    if (XT_IS_INT(val)) d = (double)XT_TO_INT(val);
    else if (val == XT_TRUE) d = 1.0;
    else if (XT_IS_REAL_PTR(val)) {
        XTObject* obj = (XTObject*)val;
        if (obj->type_id == XT_TYPE_FLOAT) d = ((struct { XTObject h; double v; }*)val)->v;
        else if (obj->type_id == XT_TYPE_INT) d = (double)((XTInt*)val)->value;
        else if (obj->type_id == XT_TYPE_STRING) d = atof(((XTString*)val)->data);
    }
    return (XTValue)xt_float_new(d);
}

XTValue xt_convert_to_string(XTValue val) {
    return (XTValue)xt_obj_to_string(val);
}

// --- 动态数组 (Array) 实现 ---

/**
 * @brief 创建新数组，预分配空间
 */
XTValue xt_array_new(size_t capacity) {
    XTArray* arr = (XTArray*)xt_malloc(sizeof(XTArray), XT_TYPE_ARRAY);
    arr->length = 0;
    arr->capacity = capacity > 0 ? capacity : 4; 
    arr->f64_data = NULL;
    arr->f64_capacity = 0;
    arr->elem_kind = XT_ARRAY_KIND_BOXED;
    
    if (g_current_arena) {
        arr->elements = (void**)xt_arena_alloc_raw(sizeof(void*) * arr->capacity);
        arr->elements_in_arena = 1;
    } else {
        arr->elements = (void**)malloc(sizeof(void*) * arr->capacity);
        arr->elements_in_arena = 0;
    }
    return (XTValue)arr;
}

// 小数数组:连续 double 缓冲。元素不持有引用,扩容/删除/插入都在 double 上搬移,
// 与装箱数组共用 XT_TYPE_ARRAY(长度/length 字段同布局),由 elem_kind 区分存储形态。
static void xt_array_f64_reserve(XTArray* arr, size_t need) {
    if (need <= arr->f64_capacity) return;
    size_t new_capacity = arr->f64_capacity > 0 ? arr->f64_capacity : 4;
    while (new_capacity < need) new_capacity *= 2;

    double* new_data;
    if (g_current_arena) {
        new_data = (double*)xt_arena_alloc_raw(sizeof(double) * new_capacity);
        if (arr->f64_data && arr->length > 0) {
            memcpy(new_data, arr->f64_data, sizeof(double) * arr->length);
        }
        // 旧缓冲若来自 arena,随 arena 整体回收,不单独 free
    } else {
        if (arr->f64_data && !arr->elements_in_arena) {
            new_data = (double*)realloc(arr->f64_data, sizeof(double) * new_capacity);
        } else {
            new_data = (double*)malloc(sizeof(double) * new_capacity);
            if (arr->f64_data && arr->length > 0) {
                memcpy(new_data, arr->f64_data, sizeof(double) * arr->length);
            }
        }
        arr->elements_in_arena = 0;
    }
    if (!new_data) {
        fprintf(stderr, "Fatal error: out of memory (xt_array_f64_reserve)\n");
        exit(1);
    }
    arr->f64_data = new_data;
    arr->f64_capacity = new_capacity;
}

XTValue xt_array_f64_new(size_t capacity) {
    XTArray* arr = (XTArray*)xt_malloc(sizeof(XTArray), XT_TYPE_ARRAY);
    arr->elements = NULL;
    arr->length = 0;
    arr->capacity = 0;
    arr->f64_capacity = capacity > 0 ? capacity : 4;
    arr->elem_kind = XT_ARRAY_KIND_F64;
    if (g_current_arena) {
        arr->f64_data = (double*)xt_arena_alloc_raw(sizeof(double) * arr->f64_capacity);
        arr->elements_in_arena = 1;
    } else {
        arr->f64_data = (double*)malloc(sizeof(double) * arr->f64_capacity);
        arr->elements_in_arena = 0;
    }
    if (!arr->f64_data) {
        fprintf(stderr, "Fatal error: out of memory (xt_array_f64_new)\n");
        exit(1);
    }
    return (XTValue)arr;
}

// 小数数组专用接收者校验:错类型/错形态都是明确的编程错误,不静默、不段错误。
static void xt_require_f64_array(XTValue v, const char* op) {
    if (XT_IS_REAL_PTR(v) && ((XTObject*)v)->type_id == XT_TYPE_ARRAY &&
        ((XTArray*)v)->elem_kind == XT_ARRAY_KIND_F64) {
        return;
    }
    xt_error_prefix();
    fprintf(stderr, "运行时错误: %s 的接收者不是 小数数组\n", op);
    fprintf(stderr, "  提示: 小数数组 只能由 `设 名: 小数数组 = []` 声明；普通数组请用 数组。\n");
    exit(1);
}

void xt_array_f64_append(XTValue arr_val, double value) {
    xt_require_f64_array(arr_val, "追加");
    XTArray* arr = (XTArray*)arr_val;
    xt_array_f64_reserve(arr, arr->length + 1);
    arr->f64_data[arr->length++] = value;
}

double xt_array_f64_get(XTValue arr_val, XTValue index_val) {
    xt_require_f64_array(arr_val, "取元素");
    XTArray* arr = (XTArray*)arr_val;
    int64_t index = xt_to_int(index_val);
    if (index < 0) xt_index_negative(index);
    if ((size_t)index >= arr->length) return 0.0;
    return arr->f64_data[index];
}

void xt_array_f64_set(XTValue arr_val, XTValue index_val, double value) {
    xt_require_f64_array(arr_val, "改元素");
    XTArray* arr = (XTArray*)arr_val;
    int64_t index = xt_to_int(index_val);
    if (index < 0) xt_index_negative(index);
    if ((size_t)index >= arr->length) return;
    arr->f64_data[index] = value;
}

// FFT 专用 C 内核。调用方（xt_fft_c.xt）承诺四个参数都是 小数数组，
// 且 n 等于实际长度；这里不再做 elem_kind/边界检查，换取热循环零守卫。
static void xt_fft_radix2(double* re, double* im, const double* cos_t,
                          const double* sin_t, size_t n) {
    size_t i = 1;
    size_t j = 0;
    while (i < n) {
        size_t bit = n / 2;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
        i++;
    }

    for (size_t len = 2; len <= n; len <<= 1) {
        size_t half = len >> 1;
        size_t step = n / len;
        for (size_t k = 0; k < n; k += len) {
            for (size_t t = 0; t < half; t++) {
                size_t idx = k + t;
                size_t tw = t * step;
                double wr = cos_t[tw];
                double wi = -sin_t[tw];
                double ur = re[idx];
                double ui = im[idx];
                double vr0 = re[idx + half];
                double vi0 = im[idx + half];
                double vr = vr0 * wr - vi0 * wi;
                double vi = vr0 * wi + vi0 * wr;
                re[idx] = ur + vr;
                im[idx] = ui + vi;
                re[idx + half] = ur - vr;
                im[idx + half] = ui - vi;
            }
        }
    }
}

int64_t xt_fft4096_f64(XTValue re_arr, XTValue im_arr, XTValue cos_arr,
                       XTValue sin_arr) {
    XTArray* re = (XTArray*)re_arr;
    XTArray* im = (XTArray*)im_arr;
    XTArray* cs = (XTArray*)cos_arr;
    XTArray* sn = (XTArray*)sin_arr;
    size_t n = re->length;
    if (re->elem_kind != XT_ARRAY_KIND_F64 || im->elem_kind != XT_ARRAY_KIND_F64 ||
        cs->elem_kind != XT_ARRAY_KIND_F64 || sn->elem_kind != XT_ARRAY_KIND_F64 ||
        n == 0 || n > im->length || n / 2 > cs->length || n / 2 > sn->length) {
        xt_f64array_bad_hard();
        return 0;
    }
    xt_fft_radix2(re->f64_data, im->f64_data, cs->f64_data, sn->f64_data, n);
    return 0;
}

// 数组方法接收者校验(铁律:明确的编程错误必须报错退出,不静默、不崩溃)。
// 旧实现只判"是真指针",于是把字符串/字典等**错类型对象**当 XTArray 用——
// 按数组布局读 length/elements 即越界踩内存:实测 `s.找("Xuan")` 直接段错误
// (而 `s.拼接(...)` 只报"对象不存在的方法",两条路径健壮性不一致)。
// 非指针(整/布尔/空)仍沿用各函数原有宽容返回值,不在本次改动范围内。
static const char* xt_type_label_zh(XTValue v) {
    if (!XT_IS_REAL_PTR(v)) return "非指针标量(整/布尔/空)";
    switch (((XTObject*)v)->type_id) {
        case XT_TYPE_INT:      return "整";
        case XT_TYPE_FLOAT:    return "小数";
        case XT_TYPE_STRING:   return "字符串";
        case XT_TYPE_BOOL:     return "布尔";
        case XT_TYPE_ARRAY:    return "数组";
        case XT_TYPE_DICT:     return "字典";
        case XT_TYPE_INSTANCE: return "类实例";
        case XT_TYPE_RESULT:   return "结果容器";
        case XT_TYPE_FUNCTION: return "函数";
        case XT_TYPE_BYTES:    return "字节";
    case XT_TYPE_BYTES_VIEW: return "字节视图";
        case XT_TYPE_TASK:     return "任务";
        case XT_TYPE_CHANNEL:  return "通道";
        case XT_TYPE_SOCKET:   return "网络流";
        case XT_TYPE_FILE:     return "文件句柄";
        case XT_TYPE_HANDLE:   return "外部句柄";
        case XT_TYPE_PROCESS:  return "子进程句柄";
        default:               return "其它对象";
    }
}

static void xt_require_array(XTValue v, const char* method) {
    if (!XT_IS_REAL_PTR(v)) return;                       // 非指针:走各函数原有宽容路径
    if (((XTObject*)v)->type_id == XT_TYPE_ARRAY) return; // 真数组:正常执行
    fprintf(stderr, "运行时错误: 方法 '%s' 的接收者是 %s,不是数组\n",
            method, xt_type_label_zh(v));
    fprintf(stderr, "  提示: 数组方法(追加/删/插/找/含?/包含?/连接)只能用于数组;\n");
    fprintf(stderr, "        字符串请用 截取/包含?/替换/分割;字典请用 含?/键/值/设/删。\n");
    exit(1);
}

/**
 * @brief 数组追加元素，支持 2 倍扩容
 */
void xt_array_append(XTValue arr_val, XTValue element) {
    if (!XT_IS_REAL_PTR(arr_val)) return;
    xt_require_array(arr_val, "追加");
    XTArray* arr = (XTArray*)arr_val;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        // 通用追加落到小数数组:数值化后存连续缓冲,不持有元素引用(元素本来就是裸 double)
        xt_array_f64_append(arr_val, xt_f64_of(element));
        return;
    }
    
    if (arr->length >= arr->capacity) {
        size_t new_capacity = arr->capacity == 0 ? 4 : arr->capacity * 2;
        void** new_elements;
        if (g_current_arena) {
            new_elements = (void**)xt_arena_alloc_raw(sizeof(void*) * new_capacity);
            if (arr->elements) memcpy(new_elements, arr->elements, sizeof(void*) * arr->length);
            // 旧 elements 若是 malloc 的则泄漏，但 arena 模式通常贯穿程序生命周期
        } else {
            if (arr->elements && !arr->elements_in_arena) {
                new_elements = (void**)realloc(arr->elements, sizeof(void*) * new_capacity);
            } else {
                // elements 是 arena 分配的或为空，不能用 realloc
                new_elements = (void**)malloc(sizeof(void*) * new_capacity);
                if (arr->elements) memcpy(new_elements, arr->elements, sizeof(void*) * arr->length);
            }
            arr->elements_in_arena = 0;
        }
        if (!new_elements) return;
        arr->elements = new_elements;
        arr->capacity = new_capacity;
    }
    xt_retain(element); // 持有新元素
    arr->elements[arr->length++] = (void*)element;
}

/**
 * @brief 数组索引访问
 */
XTValue xt_array_get(XTValue arr_val, XTValue index_val) {
    if (!XT_IS_REAL_PTR(arr_val)) return XT_NULL;
    xt_require_array(arr_val, "取元素");
    XTArray* arr = (XTArray*)arr_val;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        // 小数数组的元素不装箱;通用 get 若要返回 XTValue 必须临时装箱,而当前
        // 调用方(编译器索引/遍历/解构)按"借用引用"处理返回值,装箱会净漏一份。
        // 因此这里显式拒绝:下标读取必须走 小数数组 的静态快路径。
        xt_error_prefix();
        fprintf(stderr, "运行时错误: 小数数组 的下标读取需要静态类型 '小数数组'\n");
        fprintf(stderr, "  提示: 让接收变量/参数保留 `: 小数数组` 注解,编译器会直接 load double;\n");
        fprintf(stderr, "        若此处是普通 数组 变量,请勿把 小数数组 赋给它。\n");
        exit(1);
    }
    int64_t index = xt_to_int(index_val);
    if (index < 0) xt_index_negative(index);
    if ((size_t)index >= arr->length) return XT_NULL;
    return (XTValue)arr->elements[index];
}

/**
 * @brief 弹出最后一个元素
 */
XTValue xt_array_pop(XTArray* arr) {
    if (!arr || arr->header.type_id != XT_TYPE_ARRAY || arr->length == 0) return XT_NULL;
    arr->length--;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        // 弹出的裸 double 必须装箱后才能作为 XTValue 返回值(所有权随返回值移交)
        return (XTValue)xt_float_new(arr->f64_data[arr->length]);
    }
    XTValue val = (XTValue)arr->elements[arr->length];
    arr->elements[arr->length] = NULL; // 清除槽位，防止未来追加时覆盖导致泄漏
    return val;
}

/**
 * @brief 修改指定位置元素
 */
void xt_array_set(XTValue arr_val, XTValue index_val, XTValue value) {
    if (!XT_IS_REAL_PTR(arr_val)) return;
    xt_require_array(arr_val, "改元素");
    XTArray* arr = (XTArray*)arr_val;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        xt_array_f64_set(arr_val, index_val, xt_f64_of(value));
        return;
    }
    int64_t index = xt_to_int(index_val);
    if (index < 0) xt_index_negative(index);
    if ((size_t)index >= arr->length) return;
    
    xt_release((XTValue)arr->elements[index]); // 释放旧引用
    arr->elements[index] = (void*)value;
    xt_retain(value); // 持有新引用
}

/**
 * @brief 删除指定索引处的元素并前移后续元素
 */
void xt_array_remove(XTValue arr_val, XTValue index_val) {
    if (!XT_IS_REAL_PTR(arr_val)) return;
    xt_require_array(arr_val, "删");
    XTArray* arr = (XTArray*)arr_val;
    int64_t index = xt_to_int(index_val);
    if (index < 0) xt_index_negative(index);
    if ((size_t)index >= arr->length) return;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        if ((size_t)index + 1 < arr->length) {
            memmove(&arr->f64_data[index], &arr->f64_data[index + 1],
                    sizeof(double) * (arr->length - (size_t)index - 1));
        }
        arr->length--;
        return;
    }
    xt_release((XTValue)arr->elements[index]);
    for (size_t i = (size_t)index; i < arr->length - 1; i++) {
        arr->elements[i] = arr->elements[i+1];
    }
    arr->length--;
}

/**
 * @brief 插入元素到指定位置
 */
void xt_array_insert(XTValue arr_val, XTValue index_val, XTValue value) {
    if (!XT_IS_REAL_PTR(arr_val)) return;
    xt_require_array(arr_val, "插");
    XTArray* arr = (XTArray*)arr_val;
    int64_t index = xt_to_int(index_val);
    if (index < 0 || (size_t)index > arr->length) return;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        xt_array_f64_reserve(arr, arr->length + 1);
        if ((size_t)index < arr->length) {
            memmove(&arr->f64_data[index + 1], &arr->f64_data[index],
                    sizeof(double) * (arr->length - (size_t)index));
        }
        arr->f64_data[index] = xt_f64_of(value);
        arr->length++;
        return;
    }
    
    xt_array_append(arr_val, value);
    for (size_t i = arr->length - 1; i > (size_t)index; i--) {
        void* temp = arr->elements[i];
        arr->elements[i] = arr->elements[i-1];
        arr->elements[i-1] = temp;
    }
}

/**
 * @brief 检查数组是否包含某个元素 (通过 xt_compare 比较内容)
 */
XTValue xt_array_contains(XTValue arr_val, XTValue element) {
    if (!XT_IS_REAL_PTR(arr_val)) return XT_FALSE;
    xt_require_array(arr_val, "含?");
    XTArray* arr = (XTArray*)arr_val;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        double target = xt_f64_of(element);
        for (size_t i = 0; i < arr->length; i++) {
            if (arr->f64_data[i] == target) return XT_TRUE;
        }
        return XT_FALSE;
    }
    for (size_t i = 0; i < arr->length; i++) {
        if (xt_compare((XTValue)arr->elements[i], element) == 0) return XT_TRUE;
    }
    return XT_FALSE;
}

/**
 * @brief 查找元素索引，未找到返回 -1
 */
XTValue xt_array_find(XTValue arr_val, XTValue element) {
    if (!XT_IS_REAL_PTR(arr_val)) return XT_FROM_INT(-1);
    xt_require_array(arr_val, "找");
    XTArray* arr = (XTArray*)arr_val;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        double target = xt_f64_of(element);
        for (size_t i = 0; i < arr->length; i++) {
            if (arr->f64_data[i] == target) return XT_FROM_INT((int64_t)i);
        }
        return XT_FROM_INT(-1);
    }
    for (size_t i = 0; i < arr->length; i++) {
        if (xt_compare((XTValue)arr->elements[i], element) == 0) return XT_FROM_INT(i);
    }
    return XT_FROM_INT(-1);
}

/**
 * @brief 获取数组子切片
 */
XTValue xt_array_slice(XTValue arr_val, XTValue start_val) {
    if (!XT_IS_REAL_PTR(arr_val)) return xt_array_new(0);
    xt_require_array(arr_val, "截取");
    XTArray* arr = (XTArray*)arr_val;
    int64_t start = xt_to_int(start_val);
    if (start < 0) start = 0;
    if ((size_t)start >= arr->length) return xt_array_new(0);
    
    size_t new_len = arr->length - (size_t)start;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        XTValue new_arr_val = xt_array_f64_new(new_len);
        XTArray* dst = (XTArray*)new_arr_val;
        memcpy(dst->f64_data, &arr->f64_data[start], sizeof(double) * new_len);
        dst->length = new_len;
        return new_arr_val;
    }
    XTValue new_arr_val = xt_array_new(new_len);
    for (size_t i = 0; i < new_len; i++) {
        xt_array_append(new_arr_val, (XTValue)arr->elements[start + i]);
    }
    return new_arr_val;
}


// 数组.截取(起, 止):左闭右开;start/end 为裸整数,负数 end 当"到末尾"。
// issue #184:编译通道此前没有数组分支,数组.截取 会落入 xt_string_substring。
XTValue xt_array_slice_range(XTValue arr_val, int64_t start, int64_t end) {
    if (!XT_IS_REAL_PTR(arr_val)) return xt_array_new(0);
    xt_require_array(arr_val, "截取");
    XTArray* arr = (XTArray*)arr_val;
    if (start < 0) start = 0;
    if ((size_t)start > arr->length) start = (int64_t)arr->length;
    if (end < 0 || (size_t)end > arr->length) end = (int64_t)arr->length;
    if (end < start) end = start;
    size_t new_len = (size_t)(end - start);
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        XTValue new_arr_val = xt_array_f64_new(new_len);
        XTArray* dst = (XTArray*)new_arr_val;
        if (new_len > 0) memcpy(dst->f64_data, &arr->f64_data[start], sizeof(double) * new_len);
        dst->length = new_len;
        return new_arr_val;
    }
    XTValue new_arr_val = xt_array_new(new_len);
    for (size_t i = 0; i < new_len; i++) {
        xt_array_append(new_arr_val, (XTValue)arr->elements[start + i]);
    }
    return new_arr_val;
}

/**
 * @brief 生成范围整数数组 [start, end)
 */
XTValue xt_array_range(XTValue start_val, XTValue end_val) {
    int64_t start = xt_to_int(start_val);
    int64_t end = xt_to_int(end_val);
    if (start >= end) return xt_array_new(0);
    
    size_t len = (size_t)(end - start);
    XTValue new_arr_val = xt_array_new(len);
    for (int64_t i = start; i < end; i++) {
        xt_array_append(new_arr_val, XT_FROM_INT(i));
    }
    return new_arr_val;
}

// --- 实例与系统容器实现 ---

/**
 * @brief 创建玄铁类实例
 */
XTInstance* xt_instance_new(void* class_ptr, size_t field_count) {
    XTInstance* inst = (XTInstance*)xt_malloc(sizeof(XTInstance), XT_TYPE_INSTANCE);
    inst->class_ptr = class_ptr;
    
    // 初始化为一个小型的字典，以支持动态属性
    inst->capacity = 8;
    inst->size = 0;
    inst->buckets = dict_buckets_alloc((XTDict*)inst, inst->capacity);
    heap_stat_dict_new(inst->capacity, 1);
    
    return inst;
}

/**
 * @brief 创建带有状态的结果对象 (Result)
 */
void* xt_result_new(int is_success, void* value, void* error) {
    XTResult* res = (XTResult*)xt_malloc(sizeof(XTResult), XT_TYPE_RESULT);
    res->is_success = is_success;
    res->value = value;
    res->error = error;
    if (value) xt_retain((XTValue)value);
    if (error) xt_retain((XTValue)error);
    return (void*)res;
}

/**
 * @brief 创建玄铁函数对象 (用于 Lambda 和闭包)
 */
XTValue xt_func_new(void* func_ptr) {
    XTFunction* obj = (XTFunction*)xt_malloc(sizeof(XTFunction), XT_TYPE_FUNCTION);
    obj->func_ptr = func_ptr;
    obj->env = NULL;
    return (XTValue)obj;
}

// --- Socket 方法实现 (v0.2) ---

// 流.读() → 单参数版本（编译器无参调用只传 self）
static XTValue xt_socket_read_method(XTValue self) {
    if (!xt_is_real_ptr(self)) return XT_NULL;
    XTSocket* s = (XTSocket*)self;
    if (s->is_closed) return XT_NULL;
    char* data = (char*)xt_net_read(s, 4096);
    if (!data) return XT_NULL;
    XTString* str = xt_string_new(data);
    free(data);
    return (XTValue)str;
}

// 流.写(消息) / 流.发(消息) — 双参数版本
static XTValue xt_socket_write_method(XTValue self, XTValue msg) {
    if (!xt_is_real_ptr(self)) return XT_NULL;
    const char* text = "";
    if (xt_is_real_ptr(msg)) {
        XTObject* o = (XTObject*)msg;
        if (o->type_id == XT_TYPE_STRING) text = ((XTString*)msg)->data;
    }
    XTSocket* s = (XTSocket*)self;
    int rc = xt_net_write(s, text, (int)strlen(text));
    return XT_FROM_BOOL(rc > 0);
}

// 流.关() — 单参数版本
static XTValue xt_socket_close_method(XTValue self) {
    if (!xt_is_real_ptr(self)) return XT_NULL;
    xt_net_close_obj((XTSocket*)self);
    return XT_TRUE;
}

// 流.读足(字节数) — 精确读满 N 字节(阻塞上下文协议帧用;不足一直等,对端关闭返 空)
// 与 读 的差异:读 是「尽力而为」(有多少返回多少,上限不定),读足 是「恰好 N 字节」。
static XTValue xt_socket_read_exact_method(XTValue self, XTValue n_val) {
    if (!xt_is_real_ptr(self)) return XT_NULL;
    if (!XT_IS_INT(n_val)) return XT_NULL;
    int64_t want = XT_TO_INT(n_val);
    if (want <= 0) return (XTValue)xt_string_new("");
    int64_t got = 0;
    char* buf = (char*)xt_net_read_exact((void*)self, want, &got);
    if (!buf) return XT_NULL;
    XTString* str = xt_string_new_len(buf, got);   // 二进制安全
    free(buf);
    return (XTValue)str;
}

// 流.转字() — 单参数版本
static XTValue xt_socket_tostring_method(XTValue self) {
    return (XTValue)xt_string_new("Socket连接");
}

// 在 socket 对象上注册方法
void xt_socket_register_methods(XTSocket* s) {
    // socket 对象本身没有 dict——方法通过编译器硬编码路径分发
    // 此函数为空：方法在当前架构中通过 xt_dict_get 查找
    // socket 的方法在对象创建后通过编译器/字典注册
    (void)s;
}

// --- Result 方法实现 ---

XTValue xt_result_guard(XTValue v, XTValue method_val) {
    const char* method = "接着/否则";
    if (XT_IS_REAL_PTR(method_val) && ((XTObject*)method_val)->type_id == XT_TYPE_STRING) {
        method = ((XTString*)method_val)->data;
    }
    if (!XT_IS_REAL_PTR(v) || ((XTObject*)v)->type_id != XT_TYPE_RESULT) {
        fprintf(stderr, "运行时错误: 该值不是 结果 对象，不能调用 .%s\n", method);
        fprintf(stderr, "  提示: .接着/.否则 只能接在 结果 上；若要取值请先判 .成功 再取 .值\n");
        exit(1);
    }
    return v;
}

// 结果.接着(成功回调)
static XTValue xt_result_then_method(XTValue self, XTValue callback) {
    XTResult* r = (XTResult*)self;
    if (r->is_success) {
        // 调用回调：callback(value)
        typedef XTValue (*xt_cb)(XTValue);
        xt_cb cb = (xt_cb)((XTFunction*)callback)->func_ptr;
        return cb((XTValue)r->value);
    }
    return self; // 返回自己以支持链式 .否则()
}

// 结果.否则(失败回调)
static XTValue xt_result_else_method(XTValue self, XTValue callback) {
    XTResult* r = (XTResult*)self;
    if (!r->is_success) {
        typedef XTValue (*xt_cb)(XTValue);
        xt_cb cb = (xt_cb)((XTFunction*)callback)->func_ptr;
        return cb((XTValue)r->error);
    }
    return self;
}

// 辅助：用 C 函数指针填装对象字典
static void dict_set_method(XTValue obj, const char* name, void* func_ptr) {
    XTValue key = (XTValue)xt_string_new(name);
    XTValue fn  = xt_func_new(func_ptr);
    xt_dict_set(obj, key, fn);
    xt_release(key);
    xt_release(fn);
}

// --- 字符串高级操作实现 ---

/**
 * @brief 获取 UTF-8 子字符串
 */
XTString* xt_string_substring(XTString* s, int64_t start, int64_t end) {
    if (!s) return g_current_arena ? xt_string_intern_short("", 0) : xt_string_new("");
    xt_string_guard((XTValue)s, "截取");
    
    const char* p = s->data;
    const char* limit = s->data + s->length;   // issue #80:按长度走,内嵌 NUL 不再截断
    int64_t current = 0;
    const char* start_p = NULL;
    const char* end_p = NULL;
    
    while (p < limit) {
        if (current == start) start_p = p;
        if (current == end) { end_p = p; break; }
        
        unsigned char c = (unsigned char)*p;
        if (c < 0x80) p += 1;
        else if ((c & 0xE0) == 0xC0) p += 2;
        else if ((c & 0xF0) == 0xE0) p += 3;
        else if ((c & 0xF8) == 0xF0) p += 4;
        else p += 1;
        current++;
    }
    
    if (start_p && !end_p) end_p = p;
    if (!start_p) return g_current_arena ? xt_string_intern_short("", 0) : xt_string_new("");
    
    size_t len = end_p - start_p;
    // Arena:按内容驻留短子串(普通 ARC 保持每次新建)
    if (g_current_arena) return xt_string_intern_short(start_p, len);
    char* buf = (char*)malloc(len + 1);
    memcpy(buf, start_p, len);
    buf[len] = '\0';
    XTString* res = xt_string_new_len(buf, len);   // issue #80:按长度构造,内嵌 NUL 不再截断
    free(buf);
    return res;
}

/**
 * @brief 将数组元素用分隔符连接成字符串
 */
// M2 P2:数组连接一次分配结果(旧实现先 malloc 临时 buf 再 xt_string_new 复制一遍)。
// line_mode=1 表示输出行模式:项间请 "\n"+sep、末尾补 "\n"(供编译器输出列表连接)。
static XTString* xt_array_join_impl(XTValue arr_val, const char* sep_data, size_t sep_len, int line_mode) {
    if (!XT_IS_REAL_PTR(arr_val)) return xt_string_intern_short("", 0);
    XTArray* arr = (XTArray*)arr_val;
    if (arr->length == 0) return xt_string_intern_short("", 0);
    size_t n = arr->length;
    int f64 = (arr->elem_kind == XT_ARRAY_KIND_F64);
    size_t total = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        XTString* s = f64 ? xt_float_to_string(arr->f64_data[i])
                          : xt_obj_to_string((XTValue)arr->elements[i]);
        total += s->length;
        xt_release((XTValue)s);
        if (i + 1 < n) {
            if (line_mode) total += 1;
            total += sep_len;
        } else if (line_mode) {
            total += 1;
        }
    }
    XTString* res = (XTString*)xt_malloc(sizeof(XTString), XT_TYPE_STRING);
    res->length = total;
    if (g_current_arena) {
        res->data = (char*)xt_arena_alloc_raw(total + 1);
        res->data_in_arena = 1;
        res->capacity = 0;
    } else {
        res->data = (char*)malloc(total + 1);
        res->data_in_arena = 0;
        res->capacity = total;
    }
    char* p = res->data;
    for (i = 0; i < n; i++) {
        XTString* s = f64 ? xt_float_to_string(arr->f64_data[i])
                          : xt_obj_to_string((XTValue)arr->elements[i]);
        if (s && s->length) {
            memcpy(p, s->data, s->length);
            p += s->length;
        }
        xt_release((XTValue)s);
        if (i + 1 < n) {
            if (line_mode) *p++ = '\n';
            if (sep_len && sep_data) {
                memcpy(p, sep_data, sep_len);
                p += sep_len;
            }
        } else if (line_mode) {
            *p++ = '\n';
        }
    }
    *p = '\0';
    arena_stat_note_string(res->data, total, 0, 0, 0);
    return res;
}

XTString* xt_array_join(XTValue arr_val, XTString* sep) {
    return xt_array_join_impl(arr_val, sep ? sep->data : "", sep ? sep->length : 0, 0);
}

XTString* xt_array_join_lines(XTValue arr_val, XTValue sep_val) {
    XTString* sep = NULL;
    if (XT_IS_REAL_PTR(sep_val) &&
        ((XTObject*)sep_val)->magic == XT_MAGIC &&
        ((XTObject*)sep_val)->type_id == XT_TYPE_STRING) {
        sep = (XTString*)sep_val;
    }
    return xt_array_join_impl(arr_val, sep ? sep->data : "", sep ? sep->length : 0, 1);
}

int xt_string_contains(XTString* s, XTString* sub) {
    if (!s || !sub) return 0;
    xt_string_guard((XTValue)s, "包含?");
    xt_string_guard((XTValue)sub, "包含? 参数");
    return strstr(s->data, sub->data) != NULL;
}

// issue #114:前后缀判断(字节级比较;UTF-8 下与字符级等价,因为前缀/后缀是完整字节序列)
int xt_string_starts_with(XTString* s, XTString* p) {
    if (!s || !p) return 0;
    xt_string_guard((XTValue)s, "以开头");
    xt_string_guard((XTValue)p, "以开头 参数");
    if (p->length > s->length) return 0;
    if (p->length == 0) return 1;
    return memcmp(s->data, p->data, p->length) == 0;
}

int xt_string_ends_with(XTString* s, XTString* p) {
    if (!s || !p) return 0;
    xt_string_guard((XTValue)s, "以结尾");
    xt_string_guard((XTValue)p, "以结尾 参数");
    if (p->length > s->length) return 0;
    if (p->length == 0) return 1;
    return memcmp(s->data + (s->length - p->length), p->data, p->length) == 0;
}

/**
 * @brief 字符串拼接核心逻辑
 */
// data/len 级拼接核心(concat 与字面量直拼共用)
// maxrc = 原地追加的引用计数阈值:xt_rt_add 等"load+retain"路径传 2(槽位+临时引用);
// xt_string_append 自拼接路径(load 不 retain)传 1。超过即共享,走慢路径新建,不污染共享者。
static XTString* xt_concat_raw(XTString* s1, const char* d2, size_t len2, uint32_t maxrc) {
    size_t len1 = s1 ? s1->length : 0;
    size_t total_len = len1 + len2;

    // 原地追加快路径(根治拼接 O(n²)):左串独占时直接在左缓冲追加,容量不足倍增 realloc。
    // d2 指向 s1 自身数据(如 s=s+s)时自重叠 memcpy 是 UB,走慢路径。
    // 契约:返回对象与 s1 同指针,先 retain 一次预支调用方对 s1 的 release,使其净增为零。
    if (s1 && !s1->data_in_arena && d2 != s1->data) {
        uint32_t _rc = atomic_load_explicit(&s1->header.ref_count, memory_order_relaxed);
        if (_rc >= 1 && _rc <= maxrc) {
            if (s1->capacity < total_len) {
                size_t newcap = s1->capacity;
                if (newcap < 16) newcap = 16;
                while (newcap < total_len) newcap *= 2;
                char* nd = (char*)realloc(s1->data, newcap + 1);
                if (!nd) goto _slow;   // 扩容失败回退慢路径
                s1->data = nd;
                s1->capacity = newcap;
            }
            if (len2 > 0) memcpy(s1->data + len1, d2, len2);
            s1->data[total_len] = '\0';
            s1->length = total_len;
            xt_retain((XTValue)s1);
            return s1;
        }
    }

_slow:;
    // 慢路径:新建结果对象(单次拷贝,不再有历史的三重复制)
    XTString* res = (XTString*)xt_malloc(sizeof(XTString), XT_TYPE_STRING);
    res->length = total_len;
    if (g_current_arena) {
        res->data = (char*)xt_arena_alloc_raw(total_len + 1);
        res->data_in_arena = 1;
        res->capacity = 0;
    } else {
        res->data = (char*)malloc(total_len + 1);
        res->data_in_arena = 0;
        res->capacity = total_len;
    }
    if (len1 > 0) memcpy(res->data, s1->data, len1);
    if (len2 > 0) memcpy(res->data + len1, d2, len2);
    res->data[total_len] = '\0';
    arena_stat_note_string(res->data, total_len, 1, len1 == 0, len2 == 0);
    return res;
}

XTString* xt_string_concat(XTString* s1, XTString* s2) {
    if (s1) xt_string_guard((XTValue)s1, "连接");
    if (s2) xt_string_guard((XTValue)s2, "连接");
    // Arena 模式字符串不可变且数据在 Arena 中:空串拼接直接复用另一侧,避免
    // `"" & 值`(此.符 等)每次新建等价字符串。普通 ARC 保持原语义/生命周期。
    if (g_current_arena) {
        if (s1 && s1->length == 0 && s2) {
            xt_retain((XTValue)s2);
            return s2;
        }
        if (s2 && s2->length == 0 && s1) {
            xt_retain((XTValue)s1);
            return s1;
        }
        if (!s1 && s2) {
            xt_retain((XTValue)s2);
            return s2;
        }
        if (!s2 && s1) {
            xt_retain((XTValue)s1);
            return s1;
        }
    }
    // 通用拼接(+/&/示内拼接)永不原地:左串仍被变量持有而结果不写回该变量,
    // 原地追加会改写变量内容(实测 OOP/闭包场景污染崩溃)。原地追加只允许在
    // 编译期确证写回同变量的自拼接路径(xt_string_append*,maxrc=1)。
    return xt_concat_raw(s1, s2 ? s2->data : "", s2 ? s2->length : 0, 0);
}

/**
 * @brief 多操作数字符串拼接(M2 P2)
 *
 * 编译器把 a & b & c & ... 链降为一次调用:各操作数经 xt_obj_to_string 转字符串,
 * 计算总长后一次性分配结果串并拷贝,再释放转换产生的临时引用。避免每步 & 都在
 * Arena 中留下一个中间字符串(自举中 5M+ 个 concat 的主要来源)。
 * 各操作数原始值的 retain/release 仍由调用方代码生成负责(与本函数无关)。
 */
XTValue xt_string_concat_values(int64_t count, ...) {
    if (count <= 0) return (XTValue)xt_string_new("");
    XTValue small_vals[32];
    XTString* small_parts[32];
    XTValue* vals = small_vals;
    XTString** parts = small_parts;
    if (count > 32) {
        vals = (XTValue*)malloc(sizeof(XTValue) * (size_t)count);
        parts = (XTString**)malloc(sizeof(XTString*) * (size_t)count);
        if (!vals || !parts) {
            fprintf(stderr, "Fatal error: out of memory (xt_string_concat_values)\n");
            exit(1);
        }
    }
    va_list ap;
    va_start(ap, count);
    size_t total = 0;
    int64_t i;
    for (i = 0; i < count; i++) {
        vals[i] = va_arg(ap, XTValue);
        parts[i] = xt_obj_to_string(vals[i]);
        if (parts[i]) total += parts[i]->length;
    }
    va_end(ap);

    XTString* res = (XTString*)xt_malloc(sizeof(XTString), XT_TYPE_STRING);
    res->length = total;
    if (g_current_arena) {
        res->data = (char*)xt_arena_alloc_raw(total + 1);
        res->data_in_arena = 1;
        res->capacity = 0;
    } else {
        res->data = (char*)malloc(total + 1);
        res->data_in_arena = 0;
        res->capacity = total;
    }
    size_t off = 0;
    for (i = 0; i < count; i++) {
        if (parts[i] && parts[i]->length > 0) {
            memcpy(res->data + off, parts[i]->data, parts[i]->length);
            off += parts[i]->length;
        }
    }
    res->data[total] = '\0';
    for (i = 0; i < count; i++) {
        if (parts[i]) xt_release((XTValue)parts[i]);
    }
    if (count > 32) {
        free(vals);
        free(parts);
    }
    arena_stat_note_string(res->data, total, 1, 0, 0);
    return (XTValue)res;
}

/**
 * @brief 字面量直拼(s = s + "字面量" 的编译落点):零对象分配,直接按数据追加。
 * 契约同 xt_string_append:不消耗 a;原地复用时 retain 预支。
 */
XTValue xt_string_append_lit(XTValue a, const char* d, int64_t len) {
    int aStr = xt_is_real_ptr(a) && ((XTObject*)a)->type_id == XT_TYPE_STRING;
    if (aStr) return (XTValue)xt_concat_raw((XTString*)a, d, (size_t)len, 1);   // 自拼接阈值 1
    // 非字符串左值(启发误中):转字符串后拼
    XTString* s = xt_obj_to_string(a);
    XTString* r = xt_concat_raw(s, d, (size_t)len, 2);   // 新串 + ots 引用,阈值 2
    xt_release((XTValue)s);
    return (XTValue)r;
}

/**
 * @brief 通用显示接口 (由编译器 示() 语句调用)
 */
void xt_print_value(XTValue val) {
    XTString* s = xt_obj_to_string(val);
    if (s) {
        printf("%s\n", s->data);
        fflush(stdout); // 解决 MinGW 环境下的输出延迟
        xt_release((XTValue)s);
    }
}

XTString* xt_int_to_string(int64_t val) {
    char buf[32];
    sprintf(buf, "%lld", val);
    return xt_string_intern_short(buf, strlen(buf));
}

XTString* xt_float_to_string(double val) {
    char buf[64];
    sprintf(buf, "%g", val);
    return xt_string_intern_short(buf, strlen(buf));
}

/**
 * @brief 核心对象反射转字符串接口
 */
XTString* xt_obj_to_string(XTValue val) {
    if (XT_IS_INT(val)) {
        /* issue #153:合法语言值的标记整数必在 ±(2^62-1) 域内;越域只可能来自违反
           外 函 ABI 的 C 返回值。旧实现会把这种值算术右移后当普通整数打印(如
           0x7FFF... 打成 -1),这里显式拒绝,避免错值静默穿透到 字()/拼接。 */
        int64_t raw = XT_TO_INT(val);
        if (!XT_INT_IN_TAG_RANGE(raw)) {
            fprintf(stderr,
                    "[玄铁运行时错误] 字():标记整数解码超出 整 可表示域 ±(2^62-1)\n"
                    "  该值很可能来自违反 ABI 的外 函 返回值;C 侧须用 XT_FROM_INT(值) 且值在域内。\n");
            exit(1);
        }
        return xt_int_to_string(raw);
    }
    if (val == XT_TRUE) return xt_string_new("真");
    if (val == XT_FALSE) return xt_string_new("假");
    if (val == XT_NULL) return xt_string_new("空");

    if (!xt_is_real_ptr(val)) return xt_string_new("非法地址");

    XTObject* header = (XTObject*)val;
    switch (header->type_id) {
        case XT_TYPE_INT: 
            return xt_int_to_string(((XTInt*)val)->value);
        case XT_TYPE_STRING:
            xt_retain(val);
            return (XTString*)val;
        case XT_TYPE_FLOAT:
            return xt_float_to_string(((struct { XTObject h; double v; }*)val)->v);
        case XT_TYPE_BOOL:
            return xt_string_new(((XTInt*)val)->value ? "真" : "假");
        case XT_TYPE_INSTANCE:
            return xt_string_new("实例对象");
        case XT_TYPE_RESULT: {
            XTResult* r = (XTResult*)val;
            XTString* prefix = r->is_success ? xt_string_new("成功(") : xt_string_new("失败(");
            XTString* inner = xt_obj_to_string((XTValue)(r->is_success ? r->value : r->error));
            XTString* suffix = xt_string_new(")");
            XTString* res1 = xt_string_concat(prefix, inner);
            XTString* res2 = xt_string_concat(res1, suffix);
            xt_release((XTValue)prefix); xt_release((XTValue)inner);
            xt_release((XTValue)suffix); xt_release((XTValue)res1);
            return res2;
        }
        case XT_TYPE_DICT: return xt_string_new("字典对象");
        case XT_TYPE_ARRAY: return xt_string_new("数组对象");
        case XT_TYPE_SOCKET: return xt_string_new("Socket连接");
        case XT_TYPE_CHANNEL: return xt_string_new("通道对象");
        default: return xt_string_new("未知对象");
    }
}

// --- 字典 (Hash Map) 实现 ---

/**
 * @brief DJB2 哈希算法实现
 */
static uint64_t xt_hash_value(XTValue val) {
    if (XT_IS_INT(val)) return (uint64_t)XT_TO_INT(val);
    if (val == XT_TRUE) return 4;
    if (val == XT_FALSE) return 2;
    if (val == XT_NULL) return 0;
    if (!xt_is_real_ptr(val)) return (uint64_t)val;

    XTObject* obj = (XTObject*)val;
    if (obj->type_id == XT_TYPE_STRING) {
        XTString* s = (XTString*)val;
        uint64_t hash = 5381;
        for (size_t i = 0; i < s->length; i++) {
            hash = ((hash << 5) + hash) + (unsigned char)s->data[i];
        }
        return hash;
    }
    return (uint64_t)val; 
}

/**
 * @brief 通用全等比较
 */
// 数值统一提取:标记整数/布尔/整数对象/浮点对象 → double;非数值返回 0
static int _xt_as_double(XTValue v, double* out) {
    if (XT_IS_INT(v)) { *out = (double)XT_TO_INT(v); return 1; }
    if (v == XT_TRUE) { *out = 1.0; return 1; }
    if (v == XT_FALSE) { *out = 0.0; return 1; }
    if (XT_IS_REAL_PTR(v)) {
        XTObject* o = (XTObject*)v;
        if (o->type_id == XT_TYPE_FLOAT) { *out = ((struct { XTObject h; double v; }*)v)->v; return 1; }
        if (o->type_id == XT_TYPE_INT) { *out = (double)((XTInt*)v)->value; return 1; }
    }
    return 0;
}

// 公共浮点提取(编译器浮点路径用):标记整/布尔/整对象/浮点对象 → double;非数值返 0.0
double xt_f64_of(XTValue v) {
    double d = 0.0;
    _xt_as_double(v, &d);
    return d;
}

// 浮点负号(前缀 "-" 的浮点落点)
XTValue xt_fneg(XTValue v) {
    double d = 0.0;
    _xt_as_double(v, &d);
    return (XTValue)xt_float_new(-d);
}

int xt_compare(XTValue a, XTValue b) {
    if (a == b) return 0;
    if (XT_IS_INT(a) && XT_IS_INT(b)) {
        int64_t ia = XT_TO_INT(a); int64_t ib = XT_TO_INT(b);
        return (ia < ib) ? -1 : 1;
    }
    if (XT_IS_REAL_PTR(a) && XT_IS_REAL_PTR(b)) {
        XTObject* oa = (XTObject*)a; XTObject* ob = (XTObject*)b;
        if (oa->type_id == XT_TYPE_STRING && ob->type_id == XT_TYPE_STRING) {
            return strcmp(((XTString*)a)->data, ((XTString*)b)->data);
        }
    }
    // 数值比较(含混合 整/小数):原先落入指针地址比较,方向随分配顺序漂移(实测 < > == 全错)
    {
        double da, db;
        if (_xt_as_double(a, &da) && _xt_as_double(b, &db)) {
            if (da == db) return 0;
            return (da < db) ? -1 : 1;
        }
    }
    return (a < b) ? -1 : 1;
}

/**
 * @brief 字典动态扩容:负载因子超 0.75 时容量倍增并重哈希。
 * 此前字典容量恒定(默认 16),大量插入坍缩成深链(1e4 条 → 每桶 ~625 深,
 * 每次插入全链 xt_eq,O(n²)——实测比 Python 慢 9.1 倍)。
 * 遍历安全:编译器字典遍历经 xt_dict_keys 先快照键集,迭代期扩容无影响。
 */
static void xt_dict_grow(XTDict* dict) {
    size_t oldcap = dict->capacity;
    size_t newcap = oldcap * 2;
    XTDictEntry** nb = dict_buckets_alloc(dict, newcap);
    if (!nb) return;  /* 分配失败保持原表(仅性能退化,不丢数据) */
    for (size_t i = 0; i < dict->capacity; i++) {
        XTDictEntry* e = dict->buckets[i];
        while (e) {
            XTDictEntry* next = e->next;
            size_t idx = xt_hash_value(e->key) % newcap;
            e->next = nb[idx];
            nb[idx] = e;
            e = next;
        }
    }
    dict_buckets_free(dict, dict->buckets);
    dict->buckets = nb;
    dict->capacity = newcap;
    heap_stat_dict_grow(oldcap, newcap);
}

/**
 * @brief 创建字典
 */
XTValue xt_dict_new(size_t capacity) {
    if (capacity < 8) capacity = 8;
    XTDict* dict = (XTDict*)xt_malloc(sizeof(XTDict), XT_TYPE_DICT);
    dict->capacity = capacity;
    dict->size = 0;
    dict->buckets = dict_buckets_alloc(dict, capacity);
    heap_stat_dict_new(capacity, 0);
    return (XTValue)dict;
}

// ---- 字典撤销日志快照(M2 P2):编译器 if 分支类型表恢复,免整表复制 ----
// 仅对 Arena(immortal)字典生效;编译器单线程使用,begin/rollback 后进先出配对。
typedef struct {
    XTValue dict;
    XTValue key;
    XTValue old_value;
    unsigned char had;
} XTDictSnapRec;
typedef struct {
    XTValue dict;
    size_t marker;
} XTDictSnapMark;
static XTDictSnapRec* g_dict_snap_log = NULL;
static XTDictSnapMark* g_dict_snap_marks = NULL;
static size_t g_dict_snap_len = 0, g_dict_snap_cap = 0;
static size_t g_dict_snap_top = 0, g_dict_snap_marks_cap = 0;
static int g_dict_snap_suspend = 0;

static int dict_snap_protected(XTDict* dict) {
    if (g_dict_snap_top == 0) return 0;
    XTValue d = (XTValue)dict;
    if (g_dict_snap_marks[g_dict_snap_top - 1].dict == d) return 1;
    size_t i = g_dict_snap_top;
    while (i > 1) {
        i--;
        if (g_dict_snap_marks[i - 1].dict == d) return 1;
    }
    return 0;
}

static void dict_snap_record(XTDict* dict, XTValue key, int had, XTValue old_value) {
    if (g_dict_snap_suspend || g_dict_snap_top == 0) return;
    if (!dict_snap_protected(dict)) return;
    if (g_dict_snap_len == g_dict_snap_cap) {
        size_t nc = g_dict_snap_cap ? g_dict_snap_cap * 2 : 256;
        XTDictSnapRec* nl = (XTDictSnapRec*)realloc(g_dict_snap_log, nc * sizeof(XTDictSnapRec));
        if (!nl) return;
        g_dict_snap_log = nl;
        g_dict_snap_cap = nc;
    }
    g_dict_snap_log[g_dict_snap_len].dict = (XTValue)dict;
    g_dict_snap_log[g_dict_snap_len].key = key;
    g_dict_snap_log[g_dict_snap_len].old_value = old_value;
    g_dict_snap_log[g_dict_snap_len].had = (unsigned char)(had ? 1 : 0);
    g_dict_snap_len++;
    if (g_arena_stat.enabled) {
        g_arena_stat.heap_snap_records++;
        if (g_dict_snap_len > g_arena_stat.heap_snap_log_peak)
            g_arena_stat.heap_snap_log_peak = g_dict_snap_len;
        g_arena_stat.heap_snap_log_cap = g_dict_snap_cap;
    }
}

void xt_dict_snapshot_begin(XTValue dict_val) {
    if (!XT_IS_REAL_PTR(dict_val)) return;
    XTObject* obj = (XTObject*)dict_val;
    if (obj->type_id != XT_TYPE_DICT && obj->type_id != XT_TYPE_INSTANCE) return;
    if (atomic_load(&obj->ref_count) < XT_REF_COUNT_IMMORTAL) return; // 仅 Arena 字典
    if (g_dict_snap_top == g_dict_snap_marks_cap) {
        size_t nc = g_dict_snap_marks_cap ? g_dict_snap_marks_cap * 2 : 32;
        XTDictSnapMark* nm = (XTDictSnapMark*)realloc(g_dict_snap_marks, nc * sizeof(XTDictSnapMark));
        if (!nm) return;
        g_dict_snap_marks = nm;
        g_dict_snap_marks_cap = nc;
    }
    g_dict_snap_marks[g_dict_snap_top].dict = dict_val;
    g_dict_snap_marks[g_dict_snap_top].marker = g_dict_snap_len;
    g_dict_snap_top++;
    if (g_arena_stat.enabled) g_arena_stat.heap_snap_begin++;
}

void xt_dict_snapshot_rollback(XTValue dict_val) {
    if (!XT_IS_REAL_PTR(dict_val) || g_dict_snap_top == 0) return;
    if (g_dict_snap_marks[g_dict_snap_top - 1].dict != dict_val) return; // 必须后进先出配对
    size_t marker = g_dict_snap_marks[g_dict_snap_top - 1].marker;
    g_dict_snap_top--;
    if (g_arena_stat.enabled) g_arena_stat.heap_snap_rollback++;
    g_dict_snap_suspend++;
    size_t i = g_dict_snap_len;
    while (i > marker) {
        i--;
        XTDictSnapRec r = g_dict_snap_log[i];
        if (r.dict != dict_val) continue;
        if (g_arena_stat.enabled) g_arena_stat.heap_snap_undo++;
        if (r.had) xt_dict_set(dict_val, r.key, r.old_value);
        else xt_dict_remove(dict_val, r.key);
    }
    size_t write = marker;
    i = marker;
    while (i < g_dict_snap_len) {
        if (g_dict_snap_log[i].dict != dict_val) g_dict_snap_log[write++] = g_dict_snap_log[i];
        i++;
    }
    g_dict_snap_len = write;
    g_dict_snap_suspend--;
}

/**
 * @brief 字典插入/更新
 */
void xt_dict_set(XTValue dict_val, XTValue key, XTValue value) {
    if (!XT_IS_REAL_PTR(dict_val)) return;
    XTObject* obj = (XTObject*)dict_val;
    if (obj->type_id != XT_TYPE_DICT && obj->type_id != XT_TYPE_INSTANCE) return;
    XTDict* dict = (XTDict*)dict_val;
    
    uint64_t hash = xt_hash_value(key);
    size_t idx = hash % dict->capacity;

    XTDictEntry* entry = dict->buckets[idx];
    while (entry) {
        if (xt_eq(entry->key, key)) {
            dict_snap_record(dict, entry->key, 1, entry->value);
            xt_release(entry->value);
            entry->value = value;
            xt_retain(value);
            return;
        }
        entry = entry->next;
    }

    // 负载因子 > 0.75 触发倍增扩容(仅新插入路径;命中路径无成本)
    if ((dict->size + 1) * 4 > dict->capacity * 3) {
        xt_dict_grow(dict);
        idx = hash % dict->capacity;
    }

    dict_snap_record(dict, key, 0, XT_NULL);
    XTDictEntry* new_entry = dict_entry_alloc(dict);
    new_entry->key = key; new_entry->value = value;
    new_entry->next = dict->buckets[idx];
    dict->buckets[idx] = new_entry;
    size_t _dict_old_size = dict->size;
    dict->size++;
    heap_stat_entry_add(_dict_old_size, dict->size);
    xt_retain(key); xt_retain(value);
}

/**
 * @brief 字典获取
 */
XTValue xt_dict_get(XTValue dict_val, XTValue key) {
    if (!XT_IS_REAL_PTR(dict_val)) return XT_NULL;
    XTObject* obj = (XTObject*)dict_val;

    // Socket/Result 方法表分发（自举编译器通过 xt_dict_get 做成员调用）
    if (obj->type_id == XT_TYPE_SOCKET) {
        if (!xt_is_real_ptr(key)) return XT_NULL;
        const char* m = ((XTString*)key)->data;
        if (strcmp(m, "读") == 0 || strcmp(m, "read") == 0) return xt_func_new((void*)xt_socket_read_method);
        if (strcmp(m, "读足") == 0 || strcmp(m, "readn") == 0) return xt_func_new((void*)xt_socket_read_exact_method);
        if (strcmp(m, "写") == 0 || strcmp(m, "发") == 0 || strcmp(m, "write") == 0 || strcmp(m, "send") == 0) return xt_func_new((void*)xt_socket_write_method);
        if (strcmp(m, "关") == 0 || strcmp(m, "close") == 0) return xt_func_new((void*)xt_socket_close_method);
        if (strcmp(m, "转字") == 0 || strcmp(m, "toString") == 0) return xt_func_new((void*)xt_socket_tostring_method);
        return XT_NULL;
    }
    if (obj->type_id == XT_TYPE_RESULT) {
        if (!xt_is_real_ptr(key)) return XT_NULL;
        const char* m = ((XTString*)key)->data;
        if (strcmp(m, "接着") == 0 || strcmp(m, "then") == 0) return xt_func_new((void*)xt_result_then_method);
        if (strcmp(m, "否则") == 0 || strcmp(m, "else") == 0) return xt_func_new((void*)xt_result_else_method);
        return XT_NULL;
    }

    if (obj->type_id != XT_TYPE_DICT && obj->type_id != XT_TYPE_INSTANCE) return XT_NULL;
    XTDict* dict = (XTDict*)dict_val;
    if (dict->capacity == 0) return XT_NULL;
    uint64_t hash = xt_hash_value(key);
    size_t idx = hash % dict->capacity;

    XTDictEntry* entry = dict->buckets[idx];
    while (entry) {
        if (xt_eq(entry->key, key)) return entry->value;
        entry = entry->next;
    }
    return XT_NULL;
}

size_t xt_dict_size(XTValue dict_val) {
    if (!XT_IS_REAL_PTR(dict_val)) return 0;
    XTObject* obj = (XTObject*)dict_val;
    if (obj->type_id != XT_TYPE_DICT && obj->type_id != XT_TYPE_INSTANCE) return 0;
    return ((XTDict*)dict_val)->size;
}

size_t xt_array_length(XTValue arr_val) {
    if (!XT_IS_REAL_PTR(arr_val)) return 0;
    XTObject* obj = (XTObject*)arr_val;
    if (obj->type_id != XT_TYPE_ARRAY) return 0;
    return ((XTArray*)arr_val)->length;
}

int xt_dict_contains(XTValue dict_val, XTValue key) {
    return xt_dict_get(dict_val, key) != XT_NULL;
}

/**
 * @brief 统一成员获取接口
 */
XTValue xt_get_member(XTValue obj_val, XTValue key_val) {
    if (!XT_IS_REAL_PTR(obj_val)) return XT_NULL;
    XTObject* obj = (XTObject*)obj_val;

    // 字典/实例类型——标准字典查找
    if (obj->type_id == XT_TYPE_DICT || obj->type_id == XT_TYPE_INSTANCE) {
        return xt_dict_get(obj_val, key_val);
    }

    // Socket 方法分发
    if (obj->type_id == XT_TYPE_SOCKET) {
        if (!xt_is_real_ptr(key_val)) return XT_NULL;
        const char* method = ((XTString*)key_val)->data;
        if (strcmp(method, "读") == 0 || strcmp(method, "read") == 0)
            return xt_func_new((void*)xt_socket_read_method);
        if (strcmp(method, "读足") == 0 || strcmp(method, "readn") == 0)
            return xt_func_new((void*)xt_socket_read_exact_method);
        if (strcmp(method, "写") == 0 || strcmp(method, "发") == 0 || strcmp(method, "write") == 0 || strcmp(method, "send") == 0)
            return xt_func_new((void*)xt_socket_write_method);
        if (strcmp(method, "关") == 0 || strcmp(method, "close") == 0)
            return xt_func_new((void*)xt_socket_close_method);
        return XT_NULL;
    }

    // Result 方法分发
    if (obj->type_id == XT_TYPE_RESULT) {
        if (!xt_is_real_ptr(key_val)) return XT_NULL;
        const char* method = ((XTString*)key_val)->data;
        if (strcmp(method, "接着") == 0 || strcmp(method, "then") == 0)
            return xt_func_new((void*)xt_result_then_method);
        if (strcmp(method, "否则") == 0 || strcmp(method, "else") == 0)
            return xt_func_new((void*)xt_result_else_method);
        return XT_NULL;
    }

    return XT_NULL;
}

XTValue xt_dict_keys(XTValue dict_val) {
    if (!XT_IS_REAL_PTR(dict_val)) return XT_NULL;
    XTObject* obj = (XTObject*)dict_val;
    if (obj->type_id != XT_TYPE_DICT && obj->type_id != XT_TYPE_INSTANCE) return XT_NULL;
    XTDict* dict = (XTDict*)dict_val;
    XTValue arr = xt_array_new(dict->size);
    for (size_t i = 0; i < dict->capacity; i++) {
        XTDictEntry* entry = dict->buckets[i];
        while (entry) { xt_array_append(arr, entry->key); entry = entry->next; }
    }
    return arr;
}

XTValue xt_dict_values(XTValue dict_val) {
    if (!XT_IS_REAL_PTR(dict_val)) return XT_NULL;
    XTDict* dict = (XTDict*)dict_val;
    XTValue arr = xt_array_new(dict->size);
    for (size_t i = 0; i < dict->capacity; i++) {
        XTDictEntry* entry = dict->buckets[i];
        while (entry) { xt_array_append(arr, entry->value); entry = entry->next; }
    }
    return arr;
}

void xt_dict_remove(XTValue dict_val, XTValue key) {
    if (!XT_IS_REAL_PTR(dict_val)) return;
    XTDict* dict = (XTDict*)dict_val;
    uint64_t hash = xt_hash_value(key) % dict->capacity;
    XTDictEntry* entry = dict->buckets[hash];
    XTDictEntry* prev = NULL;
    while (entry) {
        if (xt_compare(entry->key, key) == 0) {
            dict_snap_record(dict, entry->key, 1, entry->value);
            if (prev) prev->next = entry->next; else dict->buckets[hash] = entry->next;
            xt_release(entry->key); xt_release(entry->value);
            dict_entry_free(dict, entry);
            size_t _rem_old_size = dict->size;
            heap_stat_entry_remove(_rem_old_size, _rem_old_size - 1);
            dict->size--; return;
        }
        prev = entry; entry = entry->next;
    }
}

void xt_dict_del_key(XTValue dict_val, XTValue key) {
    xt_dict_remove(dict_val, key);
}

int xt_eq(XTValue a, XTValue b) {
    return xt_compare(a, b) == 0;
}

/* 类型判断(`是` 中缀/类型分支的运行时支撑):类型名兼容 GSC 别名(整/整数、字/字符串…)。
   未知名称返 0(假),绝不臆断。 */
int xt_is_type(XTValue v, XTValue name) {
    if (!xt_is_real_ptr(name) || ((XTObject*)name)->type_id != XT_TYPE_STRING) return 0;
    const char* s = ((XTString*)name)->data;
    if (!s) return 0;
    if (!strcmp(s, "整") || !strcmp(s, "整数")) {
        return XT_IS_INT(v) || (xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_INT);
    }
    if (!strcmp(s, "小数") || !strcmp(s, "浮点")) {
        return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_FLOAT;
    }
    if (!strcmp(s, "字") || !strcmp(s, "字符串")) {
        return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_STRING;
    }
    if (!strcmp(s, "布尔") || !strcmp(s, "逻辑")) {
        return v == XT_TRUE || v == XT_FALSE;
    }
    if (!strcmp(s, "数组")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_ARRAY;
    if (!strcmp(s, "字典")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_DICT;
    if (!strcmp(s, "结果")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_RESULT;
    if (!strcmp(s, "实例")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_INSTANCE;
    if (!strcmp(s, "字节")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_BYTES;
    if (!strcmp(s, "字节视图")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_BYTES_VIEW;
    if (!strcmp(s, "任务")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_TASK;
    if (!strcmp(s, "道") || !strcmp(s, "通道")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_CHANNEL;
    if (!strcmp(s, "函数")) return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_FUNCTION;
    if (!strcmp(s, "空")) return v == XT_NULL;
    return 0;
}

// --- 文件 I/O 系统原语 ---

#ifdef _WIN32
static wchar_t* xt_utf8_to_utf16(const char* utf8_str) {
    if (!utf8_str) return NULL;
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8_str, -1, NULL, 0);
    if (len <= 0) return NULL;
    wchar_t* wstr = (wchar_t*)malloc(len * sizeof(wchar_t));
    if (wstr) {
        MultiByteToWideChar(CP_UTF8, 0, utf8_str, -1, wstr, len);
    }
    return wstr;
}

static char* xt_utf16_to_utf8(const wchar_t* wstr) {
    if (!wstr) return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char* utf8_str = (char*)malloc(len);
    if (utf8_str) {
        WideCharToMultiByte(CP_UTF8, 0, wstr, -1, utf8_str, len, NULL, NULL);
    }
    return utf8_str;
}
#endif

/* ==================== 编译期嵌入资源(.nui 等) ==================== */
typedef struct {
    char* path;
    const unsigned char* data;
    size_t len;
} XTEmbedResource;

static XTEmbedResource* g_embed_resources = NULL;
static size_t g_embed_count = 0;
static size_t g_embed_cap = 0;

void xt_embed_register(const char* path, const unsigned char* data, size_t len) {
    if (!path) return;
    size_t plen = strlen(path);
    for (size_t i = 0; i < g_embed_count; i++) {
        if (g_embed_resources[i].path && strcmp(g_embed_resources[i].path, path) == 0) {
            g_embed_resources[i].data = data;
            g_embed_resources[i].len = len;
            return;
        }
    }
    if (g_embed_count == g_embed_cap) {
        size_t ncap = g_embed_cap ? g_embed_cap * 2 : 16;
        XTEmbedResource* n = (XTEmbedResource*)realloc(g_embed_resources, ncap * sizeof(XTEmbedResource));
        if (!n) {
            fprintf(stderr, "错误: 嵌入资源表分配失败\n");
            exit(1);
        }
        g_embed_resources = n;
        g_embed_cap = ncap;
    }
    char* copy = (char*)malloc(plen + 1);
    if (!copy) {
        fprintf(stderr, "错误: 嵌入资源路径分配失败\n");
        exit(1);
    }
    memcpy(copy, path, plen + 1);
    g_embed_resources[g_embed_count].path = copy;
    g_embed_resources[g_embed_count].data = data;
    g_embed_resources[g_embed_count].len = len;
    g_embed_count++;
}

int xt_embed_lookup(const char* path, const unsigned char** out_data, size_t* out_len) {
    if (!path) return 0;
    for (size_t i = 0; i < g_embed_count; i++) {
        if (g_embed_resources[i].path && strcmp(g_embed_resources[i].path, path) == 0) {
            if (out_data) *out_data = g_embed_resources[i].data;
            if (out_len) *out_len = g_embed_resources[i].len;
            return 1;
        }
    }
    return 0;
}

/**
 * @brief 文件读取(磁盘)
 */
static XTValue xt_file_read_fs(XTValue path_val) {
    if (!XT_IS_REAL_PTR(path_val)) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    XTObject* obj = (XTObject*)path_val;
    if (obj->type_id != XT_TYPE_STRING) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    XTString* path = (XTString*)path_val;
    FILE* f = NULL;
#ifdef _WIN32
    wchar_t* wpath = xt_utf8_to_utf16(path->data);
    if (wpath) {
        f = _wfopen(wpath, L"rb");
        free(wpath);
    }
#else
    f = fopen(path->data, "rb");
#endif
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法打开文件"));

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法获取文件大小"));
    }
    long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法获取文件大小"));
    }
    rewind(f);

    char* buf = (char*)malloc(size + 1);
    if (!buf) {
        fclose(f);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内存不足"));
    }
    size_t read = fread(buf, 1, size, f);
    fclose(f);
    buf[read] = '\0';

    XTString* content = xt_string_new_len(buf, read);
    free(buf);
    return (XTValue)xt_result_new(1, (void*)content, NULL);
}

XTValue xt_file_read_external(XTValue path_val) {
    return xt_file_read_fs(path_val);
}

XTValue xt_file_read(XTValue path_val) {
    if (XT_IS_REAL_PTR(path_val) && ((XTObject*)path_val)->type_id == XT_TYPE_STRING) {
        XTString* p = (XTString*)path_val;
        const unsigned char* data = NULL;
        size_t len = 0;
        if (xt_embed_lookup(p->data, &data, &len)) {
            XTString* content = xt_string_new_len((const char*)data, len);
            return (XTValue)xt_result_new(1, (void*)content, NULL);
        }
    }
    return xt_file_read_fs(path_val);
}

/**
 * @brief 文件写入
 */
XTValue xt_file_write(XTValue path_val, XTValue content_val) {
    if (!xt_is_real_ptr(path_val)) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    XTObject* obj = (XTObject*)path_val;
    if (obj->type_id != XT_TYPE_STRING) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    XTString* path = (XTString*)path_val;
    if (!path->data) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径数据为空"));

    // issue #122:字节 必须原文落盘——此前统一走 xt_obj_to_string,字节 命中 default 分支,
    // 写出的内容是占位文本「未知对象」。fwrite 本身二进制安全,只差让 字节 对象直达。
    int is_bytes = xt_is_real_ptr(content_val) && ((XTObject*)content_val)->type_id == XT_TYPE_BYTES;
    XTBytes* bytes = is_bytes ? (XTBytes*)content_val : NULL;
    XTString* content = is_bytes ? NULL : xt_obj_to_string(content_val);
    if (!is_bytes && (!content || !content->data)) {
        if (content) xt_release((XTValue)content);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内容转换失败"));
    }
    const uint8_t* src = is_bytes ? bytes->data : (const uint8_t*)content->data;
    size_t src_len = is_bytes ? bytes->length : (size_t)content->length;

    FILE* f = NULL;
#ifdef _WIN32
    wchar_t* wpath = xt_utf8_to_utf16(path->data);
    if (wpath) {
        f = _wfopen(wpath, L"wb");
        free(wpath);
    }
#else
    f = fopen(path->data, "wb");
#endif
    if (!f) { 
        if (content) xt_release((XTValue)content); 
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法写入文件 (打开失败)")); 
    }
    // 铁律:对明确的错误宁可报错退出也不静默跳过——旧实现忽略 fwrite/fflush/fclose 的返回值,
    // 磁盘满或短写时会"成功"返回,调用方与用户都看不到内容其实没落盘。
    size_t written = fwrite(src, 1, src_len, f);
    int flush_rc = fflush(f);
    int close_rc = fclose(f);
    if (written != src_len || flush_rc != 0 || close_rc != 0) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "写文件失败: %s (写入 %llu/%d 字节, fflush=%d, fclose=%d)",
                 path->data, (unsigned long long)written, (int)src_len, flush_rc, close_rc);
        if (content) xt_release((XTValue)content);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new(msg));
    }
    if (content) xt_release((XTValue)content);
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

// 删除文件(带重试):
//   1) 语言层此前没有删除 API,只能 执("cmd /c del …") —— 该写法有两个实打实的坑:
//      路径里的正斜杠会被 cmd 当作开关前缀(实测 temp/_p1.txt → "Invalid switch"),
//      且 执 的失败结果常被调用方忽略 → 静默不删。
//   2) Windows 上文件常在句柄刚释放/杀软扫描的瞬间短暂不可删,故此处按间隔重试。
//   3) 结果是 结果 容器:成功 → 值=真;失败(含文件不存在)→ 错误带最后一次系统错误码。
// 铁律:绝不静默失败;调用方必须检查 结果。
XTValue xt_file_delete(XTValue path_val) {
    if (!xt_is_real_ptr(path_val)) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    XTObject* obj = (XTObject*)path_val;
    if (obj->type_id != XT_TYPE_STRING) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    XTString* path = (XTString*)path_val;
    if (!path->data || path->length == 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径为空"));

    const int max_attempts = 10;
    int last_err = 0;
    int attempts = 0;
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        int rc;
        attempts = attempt + 1;
#ifdef _WIN32
        wchar_t* wpath = xt_utf8_to_utf16(path->data);
        if (!wpath) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径转换失败"));
        rc = DeleteFileW(wpath) ? 0 : -1;
        if (rc != 0) last_err = (int)GetLastError();
        free(wpath);
        // 文件不存在属明确错误,不重试(重试也不会变出来)
        if (rc != 0 && last_err == ERROR_FILE_NOT_FOUND) break;
#else
        errno = 0;
        rc = remove(path->data);
        if (rc != 0) last_err = errno;
        if (rc != 0 && last_err == ENOENT) break;
#endif
        if (rc == 0) return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
        // 共享冲突/占用类错误:短等后重试(句柄释放与杀软扫描常在毫秒级完成)
        _sched_sleep_us(20000 * (attempt + 1));
    }
    char msg[320];
#ifdef _WIN32
    snprintf(msg, sizeof(msg), "删除失败: %s (尝试 %d 次, 系统错误码 %d)", path->data, attempts, last_err);
#else
    snprintf(msg, sizeof(msg), "删除失败: %s (尝试 %d 次, 系统错误码 %d)", path->data, attempts, last_err);
#endif
    return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new(msg));
}

XTValue xt_file_exists(XTValue path_val) {
    if (!xt_is_real_ptr(path_val)) return XT_FALSE;
    XTObject* obj = (XTObject*)path_val;
    if (obj->type_id != XT_TYPE_STRING) return XT_FALSE;
    XTString* path = (XTString*)path_val;
    if (!path->data) return XT_FALSE;
    if (xt_embed_lookup(path->data, NULL, NULL)) return XT_TRUE;

#ifdef _WIN32
    wchar_t* wpath = xt_utf8_to_utf16(path->data);
    if (wpath) {
        struct _stat64 st;
        int res = _wstat64(wpath, &st);
        free(wpath);
        return res == 0 ? XT_TRUE : XT_FALSE;
    }
#else
    struct stat st;
    return stat(path->data, &st) == 0 ? XT_TRUE : XT_FALSE;
#endif
    return XT_FALSE;
}


// 路径状态探查(文件.信息/是文件?/是目录? 共用)。返回 0 成功,否则 errno。
static int xt_path_stat(const char* utf8_path, int* is_dir, int* is_reg) {
    *is_dir = 0;
    *is_reg = 0;
    if (!utf8_path) return EINVAL;
#ifdef _WIN32
    wchar_t* wpath = xt_utf8_to_utf16(utf8_path);
    if (!wpath) return EINVAL;
    struct _stat64 st;
    int rc = _wstat64(wpath, &st);
    int err = errno;
    free(wpath);
    if (rc != 0) return err ? err : ENOENT;
    *is_dir = (st.st_mode & _S_IFDIR) != 0;
    *is_reg = (st.st_mode & _S_IFREG) != 0;
    return 0;
#else
    struct stat st;
    if (stat(utf8_path, &st) != 0) return errno ? errno : ENOENT;
    *is_dir = S_ISDIR(st.st_mode);
    *is_reg = S_ISREG(st.st_mode);
    return 0;
#endif
}

// 目标路径的父目录是否存在:用于区分「路径本身不存在」与「父目录不存在」
static int xt_parent_exists(const char* utf8_path) {
    if (!utf8_path || !*utf8_path) return 0;
    size_t len = strlen(utf8_path);
    char* parent = (char*)malloc(len + 1);
    if (!parent) return 0;
    memcpy(parent, utf8_path, len + 1);
    size_t cut = len;
    while (cut > 1 && parent[cut - 1] != '/' && parent[cut - 1] != '\\') cut--;
    if (cut <= 1) {
        free(parent);
        // 无上级目录:相对当前目录,视为存在
        return 1;
    }
    parent[cut] = '\0';
    int is_dir = 0, is_reg = 0;
    int exists = xt_path_stat(parent, &is_dir, &is_reg) == 0 && is_dir;
    free(parent);
    return exists;
}

static void xt_dict_set_cstr(XTValue dict, const char* key, const char* value) {
    XTValue k = (XTValue)xt_string_new(key);
    XTValue v = (XTValue)xt_string_new(value ? value : "");
    xt_dict_set(dict, k, v);
    xt_release(k);
    xt_release(v);
}

static void xt_dict_set_int(XTValue dict, const char* key, int64_t value) {
    XTValue k = (XTValue)xt_string_new(key);
    xt_dict_set(dict, k, XT_FROM_INT(value));
    xt_release(k);
}

static void xt_dict_set_bool(XTValue dict, const char* key, int value) {
    XTValue k = (XTValue)xt_string_new(key);
    xt_dict_set(dict, k, value ? XT_TRUE : XT_FALSE);
    xt_release(k);
}

// 文件.信息(路径) → 字典:
//   存在/是文件/是目录/类型/错误码/错误
// 错误码来自 stat(2) 的 errno;父目录不存在与目标不存在分开描述。
XTValue xt_file_info(XTValue path_val) {
    XTValue dict = xt_dict_new(12);
    if (!xt_is_real_ptr(path_val) || ((XTObject*)path_val)->type_id != XT_TYPE_STRING) {
        xt_dict_set_bool(dict, "存在", 0);
        xt_dict_set_bool(dict, "是文件", 0);
        xt_dict_set_bool(dict, "是目录", 0);
        xt_dict_set_cstr(dict, "类型", "不存在");
        xt_dict_set_int(dict, "错误码", EINVAL);
        xt_dict_set_cstr(dict, "错误", "路径无效");
        return dict;
    }
    XTString* path = (XTString*)path_val;
    if (xt_embed_lookup(path->data, NULL, NULL)) {
        xt_dict_set_bool(dict, "存在", 1);
        xt_dict_set_bool(dict, "是文件", 1);
        xt_dict_set_bool(dict, "是目录", 0);
        xt_dict_set_cstr(dict, "类型", "文件");
        xt_dict_set_int(dict, "错误码", 0);
        xt_dict_set_cstr(dict, "错误", "");
        return dict;
    }
    int is_dir = 0, is_reg = 0;
    int err = xt_path_stat(path->data, &is_dir, &is_reg);
    if (err == 0) {
        xt_dict_set_bool(dict, "存在", 1);
        xt_dict_set_bool(dict, "是文件", is_reg);
        xt_dict_set_bool(dict, "是目录", is_dir);
        xt_dict_set_cstr(dict, "类型", is_reg ? "文件" : (is_dir ? "目录" : "其他"));
        xt_dict_set_int(dict, "错误码", 0);
        xt_dict_set_cstr(dict, "错误", "");
        return dict;
    }
    char msg[256];
    const char* reason = xt_parent_exists(path->data) ? "目标不存在" : "父目录不存在";
    snprintf(msg, sizeof(msg), "%s (错误码 %d: %s)", reason, err, strerror(err));
    xt_dict_set_bool(dict, "存在", 0);
    xt_dict_set_bool(dict, "是文件", 0);
    xt_dict_set_bool(dict, "是目录", 0);
    xt_dict_set_cstr(dict, "类型", "不存在");
    xt_dict_set_int(dict, "错误码", err);
    xt_dict_set_cstr(dict, "错误", msg);
    return dict;
}

// 文件.是文件?/是目录?:只做精确类型判定,不存在/无权限均返假
XTValue xt_file_is_file(XTValue path_val) {
    if (!xt_is_real_ptr(path_val) || ((XTObject*)path_val)->type_id != XT_TYPE_STRING) return XT_FALSE;
    XTString* path = (XTString*)path_val;
    if (xt_embed_lookup(path->data, NULL, NULL)) return XT_TRUE;
    int is_dir = 0, is_reg = 0;
    return xt_path_stat(path->data, &is_dir, &is_reg) == 0 && is_reg ? XT_TRUE : XT_FALSE;
}

XTValue xt_file_is_dir(XTValue path_val) {
    if (!xt_is_real_ptr(path_val) || ((XTObject*)path_val)->type_id != XT_TYPE_STRING) return XT_FALSE;
    XTString* path = (XTString*)path_val;
    if (xt_embed_lookup(path->data, NULL, NULL)) return XT_FALSE;
    int is_dir = 0, is_reg = 0;
    return xt_path_stat(path->data, &is_dir, &is_reg) == 0 && is_dir ? XT_TRUE : XT_FALSE;
}

// --- 字节流 (Bytes) 实现 ---

XTValue xt_bytes_new(size_t capacity) {
    XTBytes* b = (XTBytes*)xt_malloc(sizeof(XTBytes), XT_TYPE_BYTES);
    b->data = g_current_arena ? (uint8_t*)xt_arena_alloc_raw(capacity) : (uint8_t*)malloc(capacity);
    b->length = 0; b->capacity = capacity; b->revision = 0;
    return (XTValue)b;
}

static void xt_require_bytes(XTValue v, const char* method) {
    if (XT_IS_INT(v)) return;                             // 整:走原有宽容路径
    if (XT_IS_REAL_PTR(v) && ((XTObject*)v)->type_id == XT_TYPE_BYTES) return;
    fprintf(stderr, "运行时错误: 方法 '%s' 的接收者是 %s,不是字节\n",
            method, xt_type_label_zh(v));
    fprintf(stderr, "  提示: 字节流方法只用于 字节 类型;数组请用 追加/删/插/找/含?/连接。\n");
    exit(1);
}

void xt_bytes_append_bytes(XTValue dst_val, XTValue src_val) {
    xt_require_bytes(dst_val, "追加字节集");
    xt_require_bytes(src_val, "追加字节集");
    XTBytes* dst = (XTBytes*)dst_val;
    XTBytes* src = (XTBytes*)src_val;
    if (src->length == 0) return;
    if (dst->length > SIZE_MAX - src->length) {
        fprintf(stderr, "运行时错误: 字节缓冲长度溢出\n");
        exit(1);
    }
    size_t needed = dst->length + src->length;
    if (needed > dst->capacity) {
        size_t new_capacity = dst->capacity < 8 ? 8 : dst->capacity;
        while (new_capacity < needed) {
            if (new_capacity > SIZE_MAX / 2) { new_capacity = needed; break; }
            new_capacity *= 2;
        }
        if (atomic_load(&dst->header.ref_count) >= XT_REF_COUNT_IMMORTAL) {
            uint8_t* nd = (uint8_t*)xt_arena_alloc_raw(new_capacity);
            if (!nd) { fprintf(stderr, "运行时错误: 字节缓冲扩容失败(arena)\n"); exit(1); }
            memcpy(nd, dst->data, dst->length);
            dst->data = nd;
        } else {
            uint8_t* nd = (uint8_t*)realloc(dst->data, new_capacity);
            if (!nd) { fprintf(stderr, "运行时错误: 字节缓冲扩容失败(需要 %zu 字节)\n", new_capacity); exit(1); }
            dst->data = nd;
        }
        dst->capacity = new_capacity;
    }
    memcpy(dst->data + dst->length, src->data, src->length);
    dst->length = needed;
    dst->revision++;
}

void xt_bytes_clear(XTValue bytes_val) {
    xt_require_bytes(bytes_val, "清空");
    XTBytes* b = (XTBytes*)bytes_val;
    b->length = 0;
    b->revision++;
}

XTValue xt_bytes_read_le(XTValue bytes_val, XTValue offset_val, XTValue width_val) {
    xt_require_bytes(bytes_val, "读小端");
    XTBytes* b = (XTBytes*)bytes_val;
    int64_t off = xt_to_int(offset_val);
    int64_t width = xt_to_int(width_val);
    if (width < 1 || width > 8 || off < 0 || (uint64_t)off + (uint64_t)width > b->length) {
        return XT_FROM_INT(0);
    }
    uint64_t v = 0;
    for (int64_t i = 0; i < width; i++) {
        v |= (uint64_t)b->data[off + i] << (8 * i);
    }
    if (v > (uint64_t)4611686018427387903LL) {
        fprintf(stderr, "运行时错误: 读小端 %lld 字节的结果超出整可表示域 ±(2^62-1)\n", (long long)width);
        exit(1);
    }
    return XT_FROM_INT((int64_t)v);
}

XTValue xt_bytes_write_le(XTValue bytes_val, XTValue offset_val, XTValue value_val, XTValue width_val) {
    xt_require_bytes(bytes_val, "写小端");
    XTBytes* b = (XTBytes*)bytes_val;
    int64_t off = xt_to_int(offset_val);
    int64_t width = xt_to_int(width_val);
    int64_t value = xt_to_int(value_val);
    if (width < 1 || width > 8 || off < 0 || (uint64_t)off + (uint64_t)width > b->length) {
        return XT_FALSE;
    }
    if (value < 0 || (width < 8 && (uint64_t)value >= (1ULL << (8 * width)))) {
        return XT_FALSE;
    }
    for (int64_t i = 0; i < width; i++) {
        b->data[off + i] = (uint8_t)((uint64_t)value >> (8 * i));
    }
    return XT_TRUE;
}

void xt_bytes_append(XTValue bytes_val, uint8_t b_val) {
    if (XT_IS_INT(bytes_val)) return;
    xt_require_bytes(bytes_val, "追加");
    XTBytes* b = (XTBytes*)bytes_val;
    if (b->length >= b->capacity) {
        // 容量 0 时旧实现算出 new_capacity=0:realloc(0) 释放后立刻写,必崩。
        // 同时防 capacity*2 溢出,并保证至少能容纳 length+1。
        size_t base = b->capacity < 8 ? 8 : b->capacity;
        if (base > SIZE_MAX / 2) {
            fprintf(stderr, "运行时错误: 字节缓冲容量溢出\n");
            exit(1);
        }
        size_t new_capacity = base * 2;
        if (new_capacity <= b->length) {
            if (b->length == SIZE_MAX) {
                fprintf(stderr, "运行时错误: 字节缓冲长度溢出\n");
                exit(1);
            }
            new_capacity = b->length + 1;
        }
        if (atomic_load(&b->header.ref_count) >= XT_REF_COUNT_IMMORTAL) {
            uint8_t* new_data = (uint8_t*)xt_arena_alloc_raw(new_capacity);
            if (!new_data) {
                fprintf(stderr, "运行时错误: 字节缓冲扩容失败(arena)\n");
                exit(1);
            }
            memcpy(new_data, b->data, b->length); b->data = new_data;
        } else {
            uint8_t* new_data = (uint8_t*)realloc(b->data, new_capacity);
            if (!new_data) {
                fprintf(stderr, "运行时错误: 字节缓冲扩容失败(需要 %zu 字节)\n", new_capacity);
                exit(1);
            }
            b->data = new_data;
        }
        b->capacity = new_capacity;
    }
    b->data[b->length++] = b_val;
    b->revision++;
}

// --- 任务与通道 (v0.2: 已加互斥锁保护，对接线程池) ---

XTValue xt_task_new(XTValue result) {
    XTTask* t = (XTTask*)xt_malloc(sizeof(XTTask), XT_TYPE_TASK);
    t->result = result;
    if (result != XT_NULL) xt_retain(result);
    t->status = 1;
    t->pool_id = -1;
    return (XTValue)t;
}

XTValue xt_wait(XTValue task_val) {
    if (!xt_is_real_ptr(task_val)) return XT_NULL;
    XTTask* t = (XTTask*)task_val;
    return xt_async_wait((XTValue)(uintptr_t)t);
}

// 线程池任务包装：调用 func_ptr(arg) 并返回结果
typedef struct {
    void* func_ptr;
    XTValue arg;
    XTTask* task;  // 用于完成通知
} async_ctx;

static void* async_runner(void* p) {
    async_ctx* ctx = (async_ctx*)p;
    typedef XTValue (*xt_func)(XTValue);
    xt_func f = (xt_func)ctx->func_ptr;
    XTValue result = f(ctx->arg);
    ctx->task->result = result;
    ctx->task->status = 1;
    xt_async_notify_complete(ctx->task);
    XTValue taskv = (XTValue)ctx->task;
    free(ctx);
    xt_release(taskv);  // 平衡 spawn 时 worker 侧的 retain
    return (void*)result;
}

void xt_async_notify_complete(XTTask* task) {
    if (g_scheduler && task) {
        xt_scheduler_wake_task(task);
    }
}

XTTask* xt_async_spawn(void* func_ptr, XTValue arg) {
    XTTask* t = (XTTask*)xt_malloc(sizeof(XTTask), XT_TYPE_TASK);
    t->result = XT_NULL;
    t->status = 0;  // 运行中
    async_ctx* ctx = (async_ctx*)malloc(sizeof(async_ctx));
    ctx->func_ptr = func_ptr;
    ctx->arg = arg;
    ctx->task = t;
    // worker 侧持有独立引用:裸 spawn(不赋值给变量)时调用方会立即 release 返回值,
    // 若无此引用 task 被提前 free,worker 里 ctx->task->result 写入即悬垂(实测堆损坏段错误)
    xt_retain((XTValue)t);
    t->pool_id = xt_threadpool_submit(async_runner, ctx);
    return t;
}

XTValue xt_async_wait(XTValue task) {
    // fiber 句柄 = 槽位下标+1(1..0x10000);0(空)为非法句柄
    if (task >= 1 && task <= 0x10000 && g_scheduler) {
        int fid = (int)task - 1;
        if (fid >= 0 && fid < g_scheduler->fiber_count) {
            // 只驱动用户态调度器,不为「与本次等待无关的线程池在途任务」自旋等待
            // (issue #142):预算 0 保证目标 fiber 完成后立即返回,常驻后台任务不拖慢 等待。
            _sched_run_budget(0);
            // 若调度器正被其他线程驱动,run 会立即返回;自旋等待目标 fiber 完成。
            // (主线程路径下 run 真实执行至全局静止,目标必为 DONE,此循环通常零迭代)
            while (g_scheduler->fibers[fid].status != XT_FIBER_DONE
                   && !g_scheduler->fibers[fid].result_consumed) {
                _sched_sleep_us(1000);
            }
            // 结果属主移交调用方:取出后置空再回收槽位(回收会释放状态结构体,但不碰已移交的结果)
            XTFiber* fb = &g_scheduler->fibers[fid];
            XTValue r = fb->result;
            fb->result = 0;
            fb->result_consumed = 1;
            _xt_fiber_recycle(fid);
            return r;
        }
        return XT_NULL;
    }
    XTTask* t = (XTTask*)(uintptr_t)task;
    if (!t || t->pool_id < 0) return t ? t->result : XT_NULL;
    void* raw = xt_threadpool_wait(t->pool_id);
    t->result = (XTValue)raw;
    t->status = 1;
    return t->result;
}

int xt_async_try_wait(XTValue task) {
    // fiber 句柄 = 槽位下标+1;0(空) 视为「无可等待」直接完成
    if (task == XT_NULL) return 1;
    if (task >= 1 && task <= 0x10000 && g_scheduler) {
        int fid = (int)task - 1;
        if (fid >= 0 && fid < g_scheduler->fiber_count)
            return (g_scheduler->fibers[fid].status == XT_FIBER_DONE) ? 1 : 0;
        return 1;
    }
    XTTask* t = (XTTask*)task;
    if (!t || t->pool_id < 0 || t->status == 1) return 1;
    void* raw = xt_threadpool_try_wait(t->pool_id);
    if (raw == NULL) return 0;
    t->result = (XTValue)raw;
    t->status = 1;
    return 1;
}

// 单调时钟(毫秒):fiber 内 选 切分点的超时截止计算用
int64_t xt_now_ms() {
    return _sched_now_us() / 1000;
}

// 读取已完成任务的结果值(fiber 内 等待 表达式的取值路径)。
// 调用前提:任务已完成(prologue 的 try_wait 已确认)。返回 +1 引用,由调用方释放。
XTValue xt_task_result(XTValue task) {
    if (task == XT_NULL) return XT_NULL;
    if (task >= 1 && task <= 0x10000 && g_scheduler) {
        int fid = (int)task - 1;
        if (fid >= 0 && fid < g_scheduler->fiber_count) {
            XTValue r = g_scheduler->fibers[fid].result;
            xt_retain(r);  // +1 给调用方,槽位自身引用由回收释放
            g_scheduler->fibers[fid].result_consumed = 1;
            _xt_fiber_recycle(fid);
            return r;
        }
        return XT_NULL;
    }
    XTTask* t = (XTTask*)task;
    if (!t) return XT_NULL;
    xt_retain(t->result);
    return t->result;
}

XTValue xt_channel_new(size_t capacity) {
    XTChannel* c = (XTChannel*)xt_malloc(sizeof(XTChannel), XT_TYPE_CHANNEL);
    c->buffer = (XTValue*)calloc(capacity, sizeof(XTValue));
    c->size = 0; c->capacity = capacity; c->head = 0; c->tail = 0;
    XT_CHAN_MUTEX_INIT(&c->mu);
    XT_CHAN_COND_INIT(&c->recv_cv);
    XT_CHAN_COND_INIT(&c->send_cv);
    return (XTValue)c;
}

void xt_channel_send(XTValue chan_val, XTValue val) {
    if (XT_IS_INT(chan_val)) return;
    XTChannel* c = (XTChannel*)chan_val;
    XT_CHAN_MUTEX_LOCK(&c->mu);
    if (c->size >= c->capacity) { XT_CHAN_MUTEX_UNLOCK(&c->mu); return; }
    if (c->buffer[c->tail] != XT_NULL) {
        xt_release(c->buffer[c->tail]);
    }
    c->buffer[c->tail] = val;
    xt_retain(val);
    c->tail = (c->tail + 1) % c->capacity; c->size++;
    XT_CHAN_COND_SIGNAL(&c->recv_cv);  // 唤醒接收者
    xt_scheduler_wake_task((void*)chan_val);  // 唤醒挂起在该通道上的 fiber 接收者
    XT_CHAN_MUTEX_UNLOCK(&c->mu);
}

XTValue xt_channel_receive(XTValue chan_val) {
    if (XT_IS_INT(chan_val)) return XT_NULL;
    XTChannel* c = (XTChannel*)chan_val;
    XT_CHAN_MUTEX_LOCK(&c->mu);
    if (c->size == 0) { XT_CHAN_MUTEX_UNLOCK(&c->mu); return XT_NULL; }
    XTValue val = c->buffer[c->head];
    c->buffer[c->head] = XT_NULL;
    c->head = (c->head + 1) % c->capacity; c->size--;
    XT_CHAN_COND_SIGNAL(&c->send_cv);  // 唤醒发送者
    xt_scheduler_wake_task((void*)chan_val);  // 唤醒挂起在该通道上的 fiber 发送者
    XT_CHAN_MUTEX_UNLOCK(&c->mu);
    return val;
}

// 阻塞接收：等待直到有数据或超时（-1 = 无限等待）
XTValue xt_channel_receive_blocking(XTValue chan_val, int timeout_ms) {
    if (XT_IS_INT(chan_val)) return XT_NULL;
    XTChannel* c = (XTChannel*)chan_val;
    XT_CHAN_MUTEX_LOCK(&c->mu);
    while (c->size == 0) {
        if (timeout_ms == 0) { XT_CHAN_MUTEX_UNLOCK(&c->mu); return XT_NULL; }
        // 主线程无限等待:先泵一轮用户态调度器,避免 fiber 被阻塞的主线程饿死。
        // 重入保护:调度器运行中(fiber 内普通函数间接调用到此处)不泵,退化为条件变量等待。
        // issue #142:这里只做「泵送一次/事件驱动」——预算 0,绝不为线程池在途任务自旋等待;
        // 常驻后台任务不再把主线程的通道接收卡死,数据到达由 recv_cv 正常唤醒。
        if (timeout_ms < 0 && g_scheduler && !g_scheduler->running
            && g_main_thread_id != 0 && XT_THREAD_EQ(XT_THREAD_SELF(), g_main_thread_id)) {
            XT_CHAN_MUTEX_UNLOCK(&c->mu);
            _sched_run_budget(0);
            XT_CHAN_MUTEX_LOCK(&c->mu);
            if (c->size > 0) break;
            // 泵完仍无数据:落入普通条件变量阻塞(线程池任务发送时会 signal recv_cv)
        }
        /* -1 = 无限等待:Windows 侧经模转换为 INFINITE,POSIX 侧宏内走 pthread_cond_wait */
        long wait_ms = (timeout_ms < 0) ? -1 : (long)timeout_ms;
        if (!XT_CHAN_COND_WAIT(&c->recv_cv, &c->mu, wait_ms)) {
            // timeout
            XT_CHAN_MUTEX_UNLOCK(&c->mu);
            return XT_NULL;
        }
        if (timeout_ms > 0) timeout_ms = 0;  // 只等一次
    }
    XTValue val = c->buffer[c->head];
    c->buffer[c->head] = XT_NULL;
    c->head = (c->head + 1) % c->capacity; c->size--;
    XT_CHAN_COND_SIGNAL(&c->send_cv);
    xt_scheduler_wake_task((void*)chan_val);  // 唤醒挂起在该通道上的 fiber 发送者
    XT_CHAN_MUTEX_UNLOCK(&c->mu);
    return val;
}

// 阻塞发送：等待直到有空间或超时；返回 1=成功 0=超时
int xt_channel_send_blocking(XTValue chan_val, XTValue val, int timeout_ms) {
    if (XT_IS_INT(chan_val)) return 0;
    XTChannel* c = (XTChannel*)chan_val;
    XT_CHAN_MUTEX_LOCK(&c->mu);
    while (c->size >= c->capacity) {
        if (timeout_ms == 0) { XT_CHAN_MUTEX_UNLOCK(&c->mu); return 0; }
        // 主线程无限等待:先泵一轮用户态调度器,避免 fiber 消费者被饿死(与 收 对称)
        // issue #142:同上,只泵送一次/事件驱动(预算 0),不为线程池在途任务自旋等待
        if (timeout_ms < 0 && g_scheduler && !g_scheduler->running
            && g_main_thread_id != 0 && XT_THREAD_EQ(XT_THREAD_SELF(), g_main_thread_id)) {
            XT_CHAN_MUTEX_UNLOCK(&c->mu);
            _sched_run_budget(0);
            XT_CHAN_MUTEX_LOCK(&c->mu);
            if (c->size < c->capacity) break;
        }
        /* -1 = 无限等待:Windows 侧经模转换为 INFINITE,POSIX 侧宏内走 pthread_cond_wait */
        long wait_ms = (timeout_ms < 0) ? -1 : (long)timeout_ms;
        if (!XT_CHAN_COND_WAIT(&c->send_cv, &c->mu, wait_ms)) {
            XT_CHAN_MUTEX_UNLOCK(&c->mu);
            return 0;
        }
        if (timeout_ms > 0) timeout_ms = 0;
    }
    if (c->buffer[c->tail] != XT_NULL) xt_release(c->buffer[c->tail]);
    c->buffer[c->tail] = val;
    xt_retain(val);
    c->tail = (c->tail + 1) % c->capacity; c->size++;
    XT_CHAN_COND_SIGNAL(&c->recv_cv);
    xt_scheduler_wake_task((void*)chan_val);  // 唤醒挂起在该通道上的 fiber 接收者
    XT_CHAN_MUTEX_UNLOCK(&c->mu);
    return 1;
}

// 多通道选择：轮询所有通道，返回最先就绪的索引，全空则等待并重试
int xt_channel_select(XTValue* channels, int count, int timeout_ms) {
    if (!channels || count <= 0) return -1;
    for (;;) {
        for (int i = 0; i < count; i++) {
            if (XT_IS_INT(channels[i])) continue;
            XTChannel* c = (XTChannel*)channels[i];
            XT_CHAN_MUTEX_LOCK(&c->mu);
            if (c->size > 0) {
                XT_CHAN_MUTEX_UNLOCK(&c->mu);
                return i;
            }
            XT_CHAN_MUTEX_UNLOCK(&c->mu);
        }
        if (timeout_ms == 0) return -1;
        // 主线程泵送(D1方案A):等待期间驱动用户态调度器,否则 fiber 发送者永不被驱动(实测丢数据:
        // 选([道],3000) 等到超时也收不到 fiber 发的数据)。与 收/发 的无限等待泵送同款设计。
        // issue #142:泵送只做「驱动 fiber + 就绪事件」,预算 0——绝不为线程池在途任务自旋等待,
        // 否则常驻后台任务会把 选 的等待拖成永久(旧缺陷)。超时/轮询仍由下方条件变量循环负责。
        if (g_scheduler && !g_scheduler->running
            && g_main_thread_id != 0 && XT_THREAD_EQ(XT_THREAD_SELF(), g_main_thread_id)) {
            int64_t pump_t0 = _sched_now_us();
            _sched_run_budget(0);
            int64_t pump_cost_ms = (_sched_now_us() - pump_t0) / 1000;
            // 泵完先扫一次:数据可能已在泵送期间到达
            int ready_idx = -1;
            for (int i = 0; i < count; i++) {
                if (XT_IS_INT(channels[i])) continue;
                XTChannel* c = (XTChannel*)channels[i];
                XT_CHAN_MUTEX_LOCK(&c->mu);
                int ready = (c->size > 0);
                XT_CHAN_MUTEX_UNLOCK(&c->mu);
                if (ready) { ready_idx = i; break; }
            }
            if (ready_idx >= 0) return ready_idx;
            if (timeout_ms > 0) {
                timeout_ms -= (int)pump_cost_ms;
                if (timeout_ms <= 0) return -1;
            }
        }
        for (int i = 0; i < count; i++) {
            if (XT_IS_INT(channels[i])) continue;
            XTChannel* c = (XTChannel*)channels[i];
            XT_CHAN_MUTEX_LOCK(&c->mu);
            if (c->size > 0) { XT_CHAN_MUTEX_UNLOCK(&c->mu); break; }
            long wait_ms = (timeout_ms < 0) ? 100 : (long)(timeout_ms < 100 ? timeout_ms : 100);
            XT_CHAN_COND_WAIT(&c->recv_cv, &c->mu, wait_ms);
            int had_data = (c->size > 0);
            XT_CHAN_MUTEX_UNLOCK(&c->mu);
            if (had_data) break;
        }
        if (timeout_ms > 0) {
            timeout_ms -= 100;
            if (timeout_ms <= 0) return -1;
        }
    }
}

// XTArray 包装：从数组对象提取通道句柄并调用 xt_channel_select
int xt_channel_select_array(XTValue arr_val, int timeout_ms) {
    if (!xt_is_real_ptr(arr_val)) return -1;
    XTArray* arr = (XTArray*)arr_val;
    if (arr->length == 0) return -1;
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        xt_error_prefix();
        fprintf(stderr, "运行时错误: 小数数组 不能作为通道集合传给 选\n");
        exit(1);
    }
    return xt_channel_select((XTValue*)arr->elements, (int)arr->length, timeout_ms);
}

// --- 系统原语与网络模拟 ---

XTValue xt_http_request(XTValue url_val) {
    if (!xt_is_real_ptr(url_val)) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("URL无效"));
    XTString* url = (XTString*)url_val;
    void* result = xt_net_http_get(url->data);
    // xt_net_http_get 返回 char*：成功时是响应体，失败时是错误信息
    // 用简单启发式判断开头是错误文案(http_fetch_raw 的错误前缀清单需全覆盖——
    // "TLS 握手失败"/"响应为空" 曾漏网:证书/网络失败被当成功正文返回,实测 issue #51)
    const char* resp = (const char*)result;
    if (!resp) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("请求失败"));
    if (strncmp(resp, "不支持", 9) == 0 || strncmp(resp, "无法", 6) == 0 || strncmp(resp, "HTTP", 4) == 0 ||
        strncmp(resp, "发送", 6) == 0 || strncmp(resp, "TLS 握手失败", 16) == 0 || strncmp(resp, "响应为空", 12) == 0) {
        XTString* err = xt_string_new(resp);
        free(result);
        return (XTValue)xt_result_new(0, NULL, (void*)err);
    }
    XTString* body = xt_string_new(resp);
    free(result);
    return (XTValue)xt_result_new(1, (void*)body, NULL);
}

// 以 env 感知约定调用一元闭包(供 C 侧回调使用:听/定时器等)
// 捕获环境的闭包首参为 env;无捕获则直接一元调用
XTValue xt_closure_call1(XTValue fn_val, XTValue arg) {
    if (!XT_IS_REAL_PTR(fn_val)) return XT_NULL;
    XTObject* o = (XTObject*)fn_val;
    if (o->type_id != XT_TYPE_FUNCTION) return XT_NULL;
    XTFunction* f = (XTFunction*)fn_val;
    typedef XTValue (*cb_plain)(XTValue);
    typedef XTValue (*cb_env)(XTValue, XTValue);
    if (f->env) return ((cb_env)f->func_ptr)((XTValue)f->env, arg);
    return ((cb_plain)f->func_ptr)(arg);
}

// ============================================================
// 信号处理函登记表(名字带点的顶层函数,如 函 主窗口.按钮1.被单击())
// 编译器在 main 入口、用户顶层代码之前逐个登记;界面库在事件发生时按名字取回并调用。
// ============================================================
// 表本身是普通字典:键 = 信号名字符串,值 = 函数对象。登记接管调用方对函数对象的引用;
// 查询返回持有引用(调用方按语言 ARC 约定负责释放;未登记返回 空)。
// 注:不能返回借用引用——玄铁局部变量出作用域会 release 槽位值,借用返回会被误释放,
// 导致登记表里的函数对象悬垂(实测信号第二次派发即堆损坏)。
static XTValue g_signal_table = 0;

void xt_signal_register(XTValue name_val, XTValue fn) {
    const char* name = NULL;
    if (xt_is_real_ptr(name_val) && ((XTObject*)name_val)->type_id == XT_TYPE_STRING) {
        name = ((XTString*)name_val)->data;
    }
    if (!name || !name[0]) {
        xt_release(fn);   // 无名信号无法被取回:不吞引用
        return;
    }
    if (!xt_is_real_ptr(g_signal_table)) {
        g_signal_table = xt_dict_new(16);
        if (!xt_is_real_ptr(g_signal_table)) {
            xt_release(fn);
            return;
        }
    }
    XTValue key = (XTValue)xt_string_new(name);
    xt_dict_set(g_signal_table, key, fn);   // 字典持有函数对象;同名再登记则释放旧的那个
    xt_release(key);
    xt_release(fn);                          // 接管调用方的引用
}

XTValue xt_signal_lookup(XTValue name_val) {
    if (!xt_is_real_ptr(g_signal_table) || !xt_is_real_ptr(name_val)) return XT_NULL;
    if (((XTObject*)name_val)->type_id != XT_TYPE_STRING) return XT_NULL;
    XTValue fn = xt_dict_get(g_signal_table, name_val);
    if (xt_is_real_ptr(fn)) xt_retain(fn);   // 表持有 1 份;返回给调用方的是新持有的一份
    return fn;
}

// 属性赋值约定(只在信号处理函内由编译器启用):obj 是字典/实例且含名为「置<key>」的方法
// (函数对象)时,调用 该方法(obj, value) 并返回 1;否则返回 0,由编译器按普通字段赋值处理。
// 三个实参都只借用,本函数不改变它们的引用计数;方法返回值若为对象,在此归还。
int64_t xt_prop_set(XTValue obj, XTValue key, XTValue value) {
    if (!xt_is_real_ptr(obj) || !xt_is_real_ptr(key)) return 0;
    uint32_t t = ((XTObject*)obj)->type_id;
    if (t != XT_TYPE_DICT && t != XT_TYPE_INSTANCE) return 0;
    if (((XTObject*)key)->type_id != XT_TYPE_STRING) return 0;
    XTString* k = (XTString*)key;
    if (!k->data) return 0;
    size_t n = k->length;
    char* name = (char*)malloc(n + 4);   // "置" 的 UTF-8 编码占 3 字节,再加结尾 NUL
    if (!name) return 0;
    memcpy(name, "\xE7\xBD\xAE", 3);
    memcpy(name + 3, k->data, n);
    name[n + 3] = 0;
    XTValue setter_key = (XTValue)xt_string_new(name);
    free(name);
    if (!xt_is_real_ptr(setter_key)) return 0;
    XTValue setter = xt_dict_get(obj, setter_key);
    xt_release(setter_key);
    if (!xt_is_real_ptr(setter) || ((XTObject*)setter)->type_id != XT_TYPE_FUNCTION) return 0;
    XTFunction* f = (XTFunction*)setter;
    if (!f->func_ptr) return 0;
    XTValue r;
    if (f->env) {
        typedef XTValue (*cb_env)(XTValue, XTValue, XTValue);
        r = ((cb_env)f->func_ptr)((XTValue)f->env, obj, value);
    } else {
        typedef XTValue (*cb_plain)(XTValue, XTValue);
        r = ((cb_plain)f->func_ptr)(obj, value);
    }
    xt_release(r);   // 返回值归被调方法的调用方(即这里)所有
    return 1;
}

XTValue xt_listen(XTValue port_val, XTValue callback_val, XTValue addr_val) {
    int64_t port = xt_to_int(port_val);
    if (!xt_is_real_ptr(callback_val)) {
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("回调函数无效"));
    }
    // 绑定地址:缺省(0/空)绑回环 127.0.0.1 —— 刻意不对外,要对外必须显式写 "0.0.0.0"。
    // 传了非字符串按明确错误处理,不静默回退(静默回退等于把"对外开门"当默认值)。
    const char* host = "127.0.0.1";
    if (addr_val != 0) {
        if (xt_is_real_ptr(addr_val) && ((XTObject*)addr_val)->type_id == XT_TYPE_STRING) {
            const char* s = ((XTString*)addr_val)->data;
            if (s && s[0]) host = s;
        } else {
            return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new(
                "绑定地址必须是字符串(如 \"127.0.0.1\" 仅本机 / \"0.0.0.0\" 对外)"));
        }
    }
    // 闭包整对象传递(支持捕获环境):C 侧经 xt_closure_call1 按 env 调用
    xt_retain(callback_val);  // 监听常驻,函数对象由监听持有
    int rc = xt_net_listen_fn_ex((int)port, callback_val, host);
    if (rc < 0) {
        xt_release(callback_val);
        char err[192];
        snprintf(err, sizeof(err), "监听 %s:%d 失败(地址不可用或端口被占用)", host, (int)port);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new(err));
    }
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

XTValue xt_connect(XTValue addr_val) {
    if (!xt_is_real_ptr(addr_val)) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("地址无效"));
    XTString* addr = (XTString*)addr_val;

    // 解析 host:port
    char host[256] = {0};
    int port = 80;
    const char* colon = strchr(addr->data, ':');
    if (colon) {
        size_t hlen = (size_t)(colon - addr->data);
        if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, addr->data, hlen);
        port = atoi(colon + 1);
    } else {
        size_t len = strlen(addr->data);
        if (len >= sizeof(host)) len = sizeof(host) - 1;
        memcpy(host, addr->data, len);
    }
    if (port <= 0) port = 80;

    void* sock = xt_net_connect(host, port);
    if (!sock) {
        char err[256];
        snprintf(err, sizeof(err), "无法连接到 %s", addr->data);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new(err));
    }
    return (XTValue)xt_result_new(1, sock, NULL);
}

XTValue xt_get_temp_path() {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH];
    if (GetTempPathW(MAX_PATH, wpath) > 0) {
        char* path = xt_utf16_to_utf8(wpath);
        if (path) {
            // 移除末尾的反斜杠，保持与玄铁风格一致
            size_t len = strlen(path);
            if (len > 0 && (path[len-1] == '\\' || path[len-1] == '/')) {
                path[len-1] = '\0';
            }
            int ascii = 1;
            for (size_t i = 0; i < len; i++) {
                if ((unsigned char)path[i] >= 0x80) { ascii = 0; break; }
            }
            if (ascii) {
                XTString* s = xt_string_new(path);
                free(path);
                return (XTValue)s;
            }
            free(path);
        }
    }
    /* issue #162:MinGW gcc/ld 的窄字符 argv 无法可靠处理非 ASCII 路径。
       编译器缓存/中间产物必须放在 ASCII 路径;TEMP 是中文时退回 PUBLIC
       (C:\Users\Public 通常 ASCII 且普通用户可写),再退回 C:\Windows\Temp。
       只影响编译器内部缓存,不改变用户 TEMP 语义。 */
    {
        wchar_t public_path[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"PUBLIC", public_path, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            wchar_t fallback[MAX_PATH];
            _snwprintf(fallback, MAX_PATH, L"%ls\\XuanTieTemp", public_path);
            fallback[MAX_PATH - 1] = 0;
            char* path = xt_utf16_to_utf8(fallback);
            if (path) {
                int ascii = 1;
                for (char* p = path; *p; p++) {
                    if ((unsigned char)*p >= 0x80) { ascii = 0; break; }
                }
                if (ascii) {
                    XTString* s = xt_string_new(path);
                    free(path);
                    return (XTValue)s;
                }
                free(path);
            }
        }
    }
    return (XTValue)xt_string_new("C:\\Windows\\Temp\\XuanTieTemp");
#else
    const char* tmp = getenv("TMPDIR");
    if (!tmp) tmp = "/tmp";
    return (XTValue)xt_string_new(tmp);
#endif
}

/**
 * @brief 系统指令执行 (利用 .bat 脚本解决 Windows 引号剥离问题)
 */
#ifdef _WIN32
// 无窗口管道:_wpopen 内部走 cmd /c,宿主无控制台(后台任务/服务/计划任务)时
// Windows 会为每次调用新配一个可见控制台窗口(回归测试期间表现为 CMD 频闪)。
// 自建 CreateProcessW 管道并加 CREATE_NO_WINDOW——输出照常进管道,行为不变。
static FILE* xt_popen_nowindow(const wchar_t* wcmd, HANDLE* phProc) {
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa); sa.lpSecurityDescriptor = NULL; sa.bInheritHandle = TRUE;
    HANDLE hRead = NULL, hWrite = NULL;
    if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return NULL;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
    // stdin 也给合法的空管道(STARTF_USESTDHANDLES 下手柄必须有效)
    HANDLE hInRead = NULL, hInWrite = NULL;
    if (!CreatePipe(&hInRead, &hInWrite, &sa, 0)) { CloseHandle(hRead); CloseHandle(hWrite); return NULL; }
    SetHandleInformation(hInWrite, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hInRead;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    wchar_t cmdline[1100];
    _snwprintf(cmdline, 1100, L"cmd.exe /c %ls", wcmd);
    cmdline[1099] = 0;

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    BOOL created = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(hWrite);   // 父进程必须立刻放掉写端,否则读端永远等不到 EOF
    CloseHandle(hInRead);
    if (!created) { CloseHandle(hRead); CloseHandle(hInWrite); return NULL; }
    CloseHandle(pi.hThread);
    CloseHandle(hInWrite); // 子进程 stdin 立即见 EOF
    *phProc = pi.hProcess;

    int fd = _open_osfhandle((intptr_t)hRead, _O_RDONLY | _O_TEXT);
    if (fd < 0) {
        CloseHandle(hRead);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        return NULL;
    }
    return _fdopen(fd, "r");
}

static int xt_pclose_nowindow(FILE* f, HANDLE hProc) {
    fclose(f);   // 顺带关闭底层读端句柄
    WaitForSingleObject(hProc, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(hProc, &code);
    CloseHandle(hProc);
    return (int)code;
}
#endif

XTValue xt_execute(XTValue cmd_val) {
    return xt_execute_timeout(cmd_val, XT_FROM_INT(0));
}

static XTValue _xt_execute_failure(const char* msg) {
    return (XTValue)xt_result_new(0, (void*)xt_string_new(""),
                                  (void*)xt_string_new(msg ? msg : "执行失败"));
}

/**
 * 执() 的统一实现(issue #162):Windows 直接 CreateProcessW + 管道,
 * 不再写临时 .bat;POSIX fork/exec + 进程组。输出倍增缓冲、可选超时。
 */
XTValue xt_execute_timeout(XTValue cmd_val, XTValue timeout_val) {
    if (!XT_IS_REAL_PTR(cmd_val) || ((XTObject*)cmd_val)->type_id != XT_TYPE_STRING) {
        return _xt_execute_failure("指令无效");
    }
    if (!XT_IS_INT(timeout_val)) return _xt_execute_failure("超时毫秒必须是整数");
    int64_t timeout_ms = XT_TO_INT(timeout_val);
    if (timeout_ms < 0) return _xt_execute_failure("超时毫秒不能为负");
    if (timeout_ms > 24LL * 60 * 60 * 1000) timeout_ms = 24LL * 60 * 60 * 1000;

    XTString* cmd = (XTString*)cmd_val;
    char* out = NULL;
    size_t out_len = 0;
    int exit_code = 0;
    int timed_out = 0;
    char err[512];
    if (!xt_process_exec_capture(cmd->data, timeout_ms, &out, &out_len,
                                  &exit_code, &timed_out, err, sizeof(err))) {
        free(out);
        return _xt_execute_failure(err[0] ? err : "执行失败");
    }

    if (timed_out) {
        size_t need = out_len + 160;
        char* msg = (char*)malloc(need);
        if (msg) {
            snprintf(msg, need, "执行超时(> %lld 毫秒),已终止子进程树。输出: %.*s",
                     (long long)timeout_ms, (int)(out_len > 16384 ? 16384 : out_len),
                     out ? out : "");
        }
        XTValue r = _xt_execute_failure(msg ? msg : "执行超时");
        free(msg);
        free(out);
        return r;
    }

    if (exit_code != 0) {
        /* 错误消息要带诊断输出,但不能把 64MiB 全塞进错误对象:保留前 16KiB。 */
        size_t show = out_len > 16384 ? 16384 : out_len;
        size_t need = show + 192;
        char* msg = (char*)malloc(need);
        if (msg) {
            snprintf(msg, need, "执行失败 (退出码: %d). 输出: %.*s%s",
                     exit_code, (int)show, out ? out : "",
                     out_len > show ? "…(输出已截断)" : "");
        }
        XTValue r = _xt_execute_failure(msg ? msg : "执行失败");
        free(msg);
        free(out);
        return r;
    }

    XTString* res = xt_string_new_len(out ? out : "", out_len);
    free(out);
    return (XTValue)xt_result_new(1, (void*)res, NULL);
}

/**
 * @brief 标准输入读取
 */
XTValue xt_input(XTValue prompt_val) {
    if (XT_IS_REAL_PTR(prompt_val)) {
        XTString* prompt = (XTString*)prompt_val;
        printf("%s", prompt->data);
    }
    char buf[1024];
    if (fgets(buf, sizeof(buf), stdin)) {
        size_t len = strlen(buf);
        if (len > 0 && buf[len-1] == '\n') buf[len-1] = '\0';
        return (XTValue)xt_string_new(buf);
    }
    return (XTValue)xt_string_new("");
}

// ============================================================
// stdio 传输原语(LSP over stdio 等进程管道协议用)
// 关键:Windows 下 stdin/stdout 默认文本模式会把 \n 翻译成 \r\n,
// Content-Length 帧会因此错位——首次使用时惰性 _setmode 到 _O_BINARY。
// 注意:不要在 xt_init 全局做——普通程序的 示() 依赖文本模式的控制台行为。
// ============================================================
#ifdef _WIN32
static void xt_stdio_binary_once(FILE* stream, int* done) {
    if (*done) return;
    _setmode(_fileno(stream), _O_BINARY);
    *done = 1;
}
#endif

/**
 * @brief 从 stdin 精确读取 n 字节(阻塞;EOF/出错且未读满返 空;与 流.读足 语义对齐)
 * 玄铁侧: 外 函 xt_stdin_read_n(n: 整): 字
 */
XTValue xt_stdin_read_n(XTValue n_val) {
    if (!XT_IS_INT(n_val)) return XT_NULL;
    int64_t want = XT_TO_INT(n_val);
    if (want <= 0) return (XTValue)xt_string_new("");
#ifdef _WIN32
    static int s_stdin_binary = 0;
    xt_stdio_binary_once(stdin, &s_stdin_binary);
#endif
    char* buf = (char*)malloc((size_t)want);
    if (!buf) return XT_NULL;
    size_t got = 0;
    while (got < (size_t)want) {
        size_t r = fread(buf + got, 1, (size_t)want - got, stdin);
        if (r == 0) { free(buf); return XT_NULL; }   // EOF 或错误:协议对端已关闭
        got += r;
    }
    XTString* str = xt_string_new_len(buf, got);   // 二进制安全
    free(buf);
    return (XTValue)str;
}

// ============================================================
// TUI 控制台后端(字符流 库的 Windows 第二条读键路径)
// 背景:Unix 路径用 stty + /dev/tty 轮询;Windows 没有这两样,改由本组函数
// 用 ReadConsoleInputW 事件模型读键鼠,再翻译成 VT 字节流——库的解析器
// (取键节/取事件)不区分平台,只消费字节,因此 Windows 分支必须与 Unix
// 终端产生的字节流同构。不依赖 ConPTY、不创建子进程。
// 接口契约(玄铁侧 外 函 声明见 lib/字符流/字符流.xt):
//   xt_tui_enter()       进入轮询模式:保存并设置控制台模式、清陈旧输入。
//                        Windows 返 1=成功(轮询),0=无控制台/设置失败(调用方回退);
//                        非 Windows 恒返 0(stub,库不走该分支)。
//   xt_tui_leave()       恢复进入前模式;可重复调用;非 Windows no-op。
//   xt_tui_read_n(毫秒)  每次返恰好 0 或 1 字节的 字:
//                        ""=本轮超时(心跳);单字节串=一个字节;空=终端不可用。
//                        非 Windows 返 ""(stub)。
// 为什么逐字节:库的取键节按 1 字节粒度消费,多字节序列(方向键/鼠标)必须
// 排队分多次交出,否则与 Unix 每次 read 1 字节的节奏不一致,解析就会错位。
// ============================================================
#ifdef _WIN32

// 老版 MinGW 头文件不一定定义 VTP(Windows 10 1511+ 才有);数值是公开约定
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

#define XT_TUI_QUEUE_CAP 4096   // 翻译后待消费字节的环形队列容量

// 控制台句柄与进入前模式(leave 恢复用)
static HANDLE s_tui_in = INVALID_HANDLE_VALUE;
static HANDLE s_tui_out = INVALID_HANDLE_VALUE;
static DWORD  s_tui_saved_in_mode = 0;
static DWORD  s_tui_saved_out_mode = 0;
static int    s_tui_out_mode_saved = 0;   // 输出句柄模式是否已保存(输出被重定向时为 0)
static int    s_tui_active = 0;           // 是否已进入(leave 需配对)

// 鼠标上一次按键状态(判按下/释放用,取 Windows 按钮位)
static DWORD s_tui_prev_buttons = 0;

// UTF-16 代理对跨事件暂存(控制台一次 KEY_EVENT 只给一个 UTF-16 码元)
static WCHAR s_tui_high_surrogate = 0;

static unsigned char s_tui_queue[XT_TUI_QUEUE_CAP];
static size_t s_tui_qhead = 0;
static size_t s_tui_qtail = 0;
static size_t s_tui_qlen = 0;

static void _xt_tui_queue_reset(void) {
    s_tui_qhead = 0;
    s_tui_qtail = 0;
    s_tui_qlen = 0;
}

// 入队 1 字节;满则丢最旧,绝不越界(鼠标/粘贴突发可能超过容量)
static void _xt_tui_qpush(unsigned char b) {
    if (s_tui_qlen == XT_TUI_QUEUE_CAP) {
        s_tui_qhead = (s_tui_qhead + 1) % XT_TUI_QUEUE_CAP;
        s_tui_qlen--;
    }
    s_tui_queue[s_tui_qtail] = b;
    s_tui_qtail = (s_tui_qtail + 1) % XT_TUI_QUEUE_CAP;
    s_tui_qlen++;
}

static int _xt_tui_qpop(unsigned char* out) {
    if (s_tui_qlen == 0) return 0;
    *out = s_tui_queue[s_tui_qhead];
    s_tui_qhead = (s_tui_qhead + 1) % XT_TUI_QUEUE_CAP;
    s_tui_qlen--;
    return 1;
}

static void _xt_tui_qpush_str(const char* s) {
    while (*s) _xt_tui_qpush((unsigned char)*s++);
}

// 码点 → UTF-8 入队。非法标量值(孤立代理/越界)替换为 U+FFFD,不静默丢字符。
static void _xt_tui_qpush_cp(unsigned int cp) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        _xt_tui_qpush((unsigned char)cp);
    } else if (cp < 0x800) {
        _xt_tui_qpush((unsigned char)(0xC0 | (cp >> 6)));
        _xt_tui_qpush((unsigned char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        _xt_tui_qpush((unsigned char)(0xE0 | (cp >> 12)));
        _xt_tui_qpush((unsigned char)(0x80 | ((cp >> 6) & 0x3F)));
        _xt_tui_qpush((unsigned char)(0x80 | (cp & 0x3F)));
    } else {
        _xt_tui_qpush((unsigned char)(0xF0 | (cp >> 18)));
        _xt_tui_qpush((unsigned char)(0x80 | ((cp >> 12) & 0x3F)));
        _xt_tui_qpush((unsigned char)(0x80 | ((cp >> 6) & 0x3F)));
        _xt_tui_qpush((unsigned char)(0x80 | (cp & 0x3F)));
    }
}

// 无字符键(UnicodeChar==0)的 VT 序列映射(xterm 约定)。
// 方向键对应库的 1001-1004;Home/End/编辑键/功能键库当前只按 CSI 终字节报,
// 但字节格式必须与 Unix 终端一致,后续库扩展键码时不用再动后端。
static const char* _xt_tui_key_seq(WORD vk) {
    switch (vk) {
    case VK_UP:     return "\x1b[A";
    case VK_DOWN:   return "\x1b[B";
    case VK_RIGHT:  return "\x1b[C";
    case VK_LEFT:   return "\x1b[D";
    case VK_HOME:   return "\x1b[H";
    case VK_END:    return "\x1b[F";
    case VK_INSERT: return "\x1b[2~";
    case VK_DELETE: return "\x1b[3~";
    case VK_PRIOR:  return "\x1b[5~";   // PageUp
    case VK_NEXT:   return "\x1b[6~";   // PageDown
    case VK_F1:     return "\x1b[11~";
    case VK_F2:     return "\x1b[12~";
    case VK_F3:     return "\x1b[13~";
    case VK_F4:     return "\x1b[14~";
    case VK_F5:     return "\x1b[15~";
    case VK_F6:     return "\x1b[17~";
    case VK_F7:     return "\x1b[18~";
    case VK_F8:     return "\x1b[19~";
    case VK_F9:     return "\x1b[20~";
    case VK_F10:    return "\x1b[21~";
    case VK_F11:    return "\x1b[23~";
    case VK_F12:    return "\x1b[24~";
    default:        return NULL;
    }
}

// SGR 1006 鼠标序列入队:ESC[<b;x;yM(按下) / ...m(释放)。x/y 从 0 起转 1 起。
static void _xt_tui_emit_sgr(unsigned int button, SHORT x, SHORT y, int release) {
    char seq[40];
    snprintf(seq, sizeof(seq), "\x1b[<%u;%d;%d%c",
             button, (int)x + 1, (int)y + 1, release ? 'm' : 'M');
    _xt_tui_qpush_str(seq);
}

// 键盘事件 → 字节/序列入队。
// bKeyDown=假 的抬起事件一律忽略;wRepeatCount 是 Windows 的连发合并计数,
// 必须按次数重复产出,否则按住键的连发会丢。
static void _xt_tui_handle_key(const KEY_EVENT_RECORD* k) {
    if (!k->bKeyDown) return;
    int repeat = (int)k->wRepeatCount;
    if (repeat <= 0) repeat = 1;
    if (repeat > 64) repeat = 64;   // 防御异常事件灌爆队列(正常连发远小于此)
    WCHAR wc = k->uChar.UnicodeChar;

    // 上一事件存下的 UTF-16 上半代理:优先配对成完整码点
    if (s_tui_high_surrogate) {
        WCHAR hi = s_tui_high_surrogate;
        s_tui_high_surrogate = 0;
        if (wc >= 0xDC00 && wc <= 0xDFFF) {
            unsigned int cp = 0x10000u +
                (((unsigned int)(hi - 0xD800)) << 10) +
                (unsigned int)(wc - 0xDC00);
            _xt_tui_qpush_cp(cp);
            return;
        }
        _xt_tui_qpush_cp(0xFFFD);   // 上半代理后没有下半:补替换符,不静默吞
    }

    if (wc != 0) {
        if (wc >= 0xD800 && wc <= 0xDBFF) {   // 上半代理:暂存等下一事件配对
            s_tui_high_surrogate = wc;
            return;
        }
        if (wc >= 0xDC00 && wc <= 0xDFFF) {   // 孤立下半代理
            _xt_tui_qpush_cp(0xFFFD);
            return;
        }
        // 普通 Unicode 字符按 UTF-8 入队。含 Enter=13/Tab=9/Backspace=8/ESC=27,
        // 也含 Ctrl+字母的控制字符 1..26(PROCESSED 已关,原始字节就是它)。
        for (int i = 0; i < repeat; i++) _xt_tui_qpush_cp((unsigned int)wc);
        return;
    }

    // UnicodeChar==0:方向键/编辑键/功能键等无字符键
    const char* seq = _xt_tui_key_seq(k->wVirtualKeyCode);
    if (seq) {
        for (int i = 0; i < repeat; i++) _xt_tui_qpush_str(seq);
        return;
    }

    // Enter/Tab/Backspace/ESC 兜底原始字节(个别宿主这些键 UnicodeChar 给 0)
    unsigned char raw = 0;
    switch (k->wVirtualKeyCode) {
    case VK_RETURN: raw = 13; break;
    case VK_TAB:    raw = 9;  break;
    case VK_BACK:   raw = 8;  break;
    case VK_ESCAPE: raw = 27; break;
    default: break;
    }
    if (raw != 0) {
        for (int i = 0; i < repeat; i++) _xt_tui_qpush(raw);
        return;
    }

    // Ctrl+字母:个别宿主不填控制字符,这里补 1..26
    if ((k->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) &&
        k->wVirtualKeyCode >= 'A' && k->wVirtualKeyCode <= 'Z') {
        unsigned char ctl = (unsigned char)(k->wVirtualKeyCode - 'A' + 1);
        for (int i = 0; i < repeat; i++) _xt_tui_qpush(ctl);
    }
}

// 鼠标事件 → SGR 1006 序列。库的解析器只认按下/释放/滚轮;纯移动、焦点、
// 窗口大小事件一律忽略(但"移动同时按键状态变化"的事件必须上报,否则
// 按住键拖动的首次按下/末次释放会被吞)。
static void _xt_tui_handle_mouse(const MOUSE_EVENT_RECORD* m) {
    DWORD flags = m->dwEventFlags;
    unsigned int mods = 0;   // SGR 修饰位:Shift+4 / Alt+8 / Ctrl+16
    if (m->dwControlKeyState & SHIFT_PRESSED) mods += 4;
    if (m->dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) mods += 8;
    if (m->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) mods += 16;

    if (flags & MOUSE_HWHEELED) return;   // 横向滚轮:库未约定事件,忽略
    if (flags & MOUSE_WHEELED) {
        int delta = (int)(short)HIWORD(m->dwButtonState);   // 高 16 位是有符号滚动量
        if (delta > 0)      _xt_tui_emit_sgr(64 + mods, m->dwMousePosition.X, m->dwMousePosition.Y, 0);  // 上滚
        else if (delta < 0) _xt_tui_emit_sgr(65 + mods, m->dwMousePosition.X, m->dwMousePosition.Y, 0);  // 下滚
        return;   // 滚轮不改变按键按下状态
    }

    DWORD cur = m->dwButtonState &
        (FROM_LEFT_1ST_BUTTON_PRESSED | RIGHTMOST_BUTTON_PRESSED | FROM_LEFT_2ND_BUTTON_PRESSED);
    if ((flags & MOUSE_MOVED) && cur == s_tui_prev_buttons) return;   // 纯移动:忽略

    // SGR 按钮号:左=0 中=1 右=2;Windows 按钮位:左 0x1 右 0x2 中 0x4
    const DWORD win_bits[3] = {
        FROM_LEFT_1ST_BUTTON_PRESSED,
        FROM_LEFT_2ND_BUTTON_PRESSED,
        RIGHTMOST_BUTTON_PRESSED,
    };
    for (int i = 0; i < 3; i++) {
        int was = (s_tui_prev_buttons & win_bits[i]) != 0;
        int now = (cur & win_bits[i]) != 0;
        if (now && !was) {
            _xt_tui_emit_sgr((unsigned int)i + mods, m->dwMousePosition.X, m->dwMousePosition.Y, 0);   // 按下 M
        } else if (!now && was) {
            _xt_tui_emit_sgr((unsigned int)i + mods, m->dwMousePosition.X, m->dwMousePosition.Y, 1);   // 释放 m
        }
    }
    s_tui_prev_buttons = cur;
}

/**
 * @brief 进 TUI 轮询模式(Windows 控制台;非 Windows stub)
 * 玄铁侧: 外 函 xt_tui_enter(): 整
 */
XTValue xt_tui_enter(void) {
    if (s_tui_active) return XT_FROM_INT(1);   // 重复进入:保留首次保存的模式,直接成功
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD in_mode = 0;
    if (hin == NULL || hin == INVALID_HANDLE_VALUE) return XT_FROM_INT(0);
    if (!GetConsoleMode(hin, &in_mode)) return XT_FROM_INT(0);   // 管道/重定向:无控制台,调用方回退

    s_tui_in = hin;
    s_tui_saved_in_mode = in_mode;
    DWORD new_in = ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT;
    if (!SetConsoleMode(s_tui_in, new_in)) {
        fprintf(stderr, "字符流: 警告: 无法设置控制台输入模式 (错误码 %lu),回退阻塞模式\n",
                (unsigned long)GetLastError());
        s_tui_in = INVALID_HANDLE_VALUE;
        return XT_FROM_INT(0);
    }

    // 输出端:追加 VT 处理,否则 ?1049h/清屏/光标/鼠标开关只会被当普通字符打印。
    // 输出被重定向(非控制台)时降级——输入轮询仍可用,渲染字节原样写出。
    s_tui_out = INVALID_HANDLE_VALUE;
    s_tui_out_mode_saved = 0;
    if (hout != NULL && hout != INVALID_HANDLE_VALUE) {
        DWORD out_mode = 0;
        if (GetConsoleMode(hout, &out_mode)) {
            s_tui_saved_out_mode = out_mode;
            s_tui_out_mode_saved = 1;
            if (SetConsoleMode(hout, out_mode | ENABLE_PROCESSED_OUTPUT |
                                     ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                s_tui_out = hout;
            } else {
                fprintf(stderr, "字符流: 警告: 控制台输出不支持 VT 处理 (错误码 %lu),渲染可能错乱\n",
                        (unsigned long)GetLastError());
                s_tui_out = hout;   // 模式没设上也要在 leave 时还原(设原值无害)
            }
        }
    }

    FlushConsoleInputBuffer(s_tui_in);   // 清陈旧输入,避免进 TUI 首拍吃到历史按键
    _xt_tui_queue_reset();
    s_tui_high_surrogate = 0;
    s_tui_prev_buttons = 0;
    s_tui_active = 1;
    return XT_FROM_INT(1);
}

/**
 * @brief 恢复进入前控制台模式(Windows;非 Windows no-op)
 * 玄铁侧: 外 函 xt_tui_leave(): 空
 */
void xt_tui_leave(void) {
    if (!s_tui_active) return;
    // 先把 stdout 缓冲里的 VT 恢复序列真正写到控制台,再关 VTP——
    // 否则缓冲后落地的 ESC 序列会变字面字符(库已按"先打印后 leave"调用,这里兜底)。
    fflush(stdout);
    if (s_tui_in != INVALID_HANDLE_VALUE) {
        SetConsoleMode(s_tui_in, s_tui_saved_in_mode);   // 尽力恢复,失败也不抛
    }
    if (s_tui_out_mode_saved && s_tui_out != INVALID_HANDLE_VALUE) {
        SetConsoleMode(s_tui_out, s_tui_saved_out_mode);
    }
    s_tui_in = INVALID_HANDLE_VALUE;
    s_tui_out = INVALID_HANDLE_VALUE;
    s_tui_out_mode_saved = 0;
    s_tui_active = 0;
    _xt_tui_queue_reset();
    s_tui_high_surrogate = 0;
}

/**
 * @brief 读 TUI 输入并翻译成 VT 字节流;每次返恰好 0 或 1 字节
 * 返回:""=本轮超时(心跳);单字节串=一个字节;空=终端不可用。
 * 玄铁侧: 外 函 xt_tui_read_n(超时: 整): 字
 */
XTValue xt_tui_read_n(XTValue timeout_ms) {
    if (!XT_IS_INT(timeout_ms)) return XT_NULL;
    int64_t timeout = XT_TO_INT(timeout_ms);
    if (timeout < 0) timeout = 0;
    if (timeout > 600000) timeout = 600000;   // 上限 10 分钟,防溢出/失控
    if (!s_tui_active || s_tui_in == INVALID_HANDLE_VALUE) return XT_NULL;

    unsigned char byte;
    uint64_t deadline = GetTickCount64() + (uint64_t)timeout;
    for (;;) {
        if (_xt_tui_qpop(&byte)) {
            return (XTValue)xt_string_new_len((const char*)&byte, 1);   // 二进制安全(含 NUL 字节)
        }

        DWORD avail = 0;
        if (!GetNumberOfConsoleInputEvents(s_tui_in, &avail)) return XT_NULL;
        if (avail > 0) {
            INPUT_RECORD recs[32];
            DWORD want = avail > 32 ? 32 : avail;
            DWORD got = 0;
            if (!ReadConsoleInputW(s_tui_in, recs, want, &got)) return XT_NULL;
            if (got == 0) return XT_NULL;   // 防御:报告有事件却读不到,视为终端异常,避免空转
            for (DWORD i = 0; i < got; i++) {
                switch (recs[i].EventType) {
                case KEY_EVENT:   _xt_tui_handle_key(&recs[i].Event.KeyEvent); break;
                case MOUSE_EVENT: _xt_tui_handle_mouse(&recs[i].Event.MouseEvent); break;
                default: break;   // 窗口大小/焦点/菜单事件忽略
                }
            }
            continue;   // 回队首:本批翻译出的字节立即消费
        }

        uint64_t now = GetTickCount64();
        if (now >= deadline) return (XTValue)xt_string_new("");   // 超时:空转心跳
        DWORD wr = WaitForSingleObject(s_tui_in, (DWORD)(deadline - now));
        if (wr == WAIT_TIMEOUT) return (XTValue)xt_string_new("");
        if (wr == WAIT_FAILED) {
            // 个别宿主(远程会话/兼容层)的控制台输入句柄不可等待:退化为短睡轮询,
            // 由下一轮 GetNumberOfConsoleInputEvents 判可用性,不误报"断"。
            Sleep(1);
        } else if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) {
            return XT_NULL;
        }
    }
}

#else  // !_WIN32

// 非 Windows:Unix 路径由库自身 stty + /dev/tty 完成;这里只保证符号可链接。
// 玄铁侧: 外 函 xt_tui_enter(): 整
XTValue xt_tui_enter(void) { return XT_FROM_INT(0); }

// 玄铁侧: 外 函 xt_tui_leave(): 空
void xt_tui_leave(void) { }

// 玄铁侧: 外 函 xt_tui_read_n(超时: 整): 字  (stub:库不会走该分支,返心跳空串)
XTValue xt_tui_read_n(XTValue timeout_ms) {
    (void)timeout_ms;
    return (XTValue)xt_string_new("");
}

#endif  // _WIN32

/**
 * @brief 原样写 stdout(不加换行,写后即 flush——协议帧独占 stdout 时用)
 * 玄铁侧: 外 函 xt_stdout_write(串: 字)
 */
XTValue xt_stdout_write(XTValue s_val) {
    if (!XT_IS_REAL_PTR(s_val)) return XT_NULL;
    XTString* s = (XTString*)s_val;
    if (s->header.type_id != XT_TYPE_STRING) return XT_NULL;
#ifdef _WIN32
    static int s_stdout_binary = 0;
    xt_stdio_binary_once(stdout, &s_stdout_binary);
#endif
    fwrite(s->data, 1, s->length, stdout);
    fflush(stdout);
    return XT_NULL;
}

/**
 * @brief 原样写 stderr(日志通道:stdio 协议下 stdout 被帧独占,日志必须走这里)
 * 玄铁侧: 外 函 xt_stderr_write(串: 字)
 */
XTValue xt_stderr_write(XTValue s_val) {
    if (!XT_IS_REAL_PTR(s_val)) return XT_NULL;
    XTString* s = (XTString*)s_val;
    if (s->header.type_id != XT_TYPE_STRING) return XT_NULL;
    fwrite(s->data, 1, s->length, stderr);
    fflush(stderr);
    return XT_NULL;
}

static double xt_to_double(XTValue val);

XTValue xt_math_random(XTValue max_val) {
    int64_t max = xt_to_int(max_val);
    if (max <= 0) max = 100;
    return XT_FROM_INT(rand() % max);
}

XTValue xt_math_abs(XTValue n_val) {
    if (XT_IS_INT(n_val)) {
        int64_t v = XT_TO_INT(n_val);
        // INT64_MIN 的绝对值无法用 int64_t 表示，钳位到 INT64_MAX
        if (v == INT64_MIN) return XT_FROM_INT(INT64_MAX);
        return XT_FROM_INT(v < 0 ? -v : v);
    }
    double d = xt_to_double(n_val);
    return (XTValue)xt_float_new(fabs(d));
}

XTValue xt_math_sin(XTValue n_val) {
    return (XTValue)xt_float_new(sin(xt_to_double(n_val)));
}

XTValue xt_math_cos(XTValue n_val) {
    return (XTValue)xt_float_new(cos(xt_to_double(n_val)));
}

XTValue xt_math_sqrt(XTValue n_val) {
    return (XTValue)xt_float_new(sqrt(xt_to_double(n_val)));
}

XTValue xt_math_floor(XTValue n_val) {
    return XT_FROM_INT((int64_t)floor(xt_to_double(n_val)));
}

XTValue xt_math_ceil(XTValue n_val) {
    return XT_FROM_INT((int64_t)ceil(xt_to_double(n_val)));
}

XTValue xt_math_round(XTValue n_val) {
    return XT_FROM_INT((int64_t)round(xt_to_double(n_val)));
}

XTValue xt_math_pow(XTValue base_val, XTValue exp_val) {
    return (XTValue)xt_float_new(pow(xt_to_double(base_val), xt_to_double(exp_val)));
}

XTValue xt_math_srand(XTValue seed_val) {
    srand((unsigned int)xt_to_int(seed_val));
    return XT_NULL;
}

XTValue xt_math_max(XTValue arr_val) {
    if (!XT_IS_REAL_PTR(arr_val) || ((XTObject*)arr_val)->type_id != XT_TYPE_ARRAY) return XT_FROM_INT(0);
    XTArray* arr = (XTArray*)arr_val;
    if (arr->length == 0) return XT_FROM_INT(0);
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        double m = arr->f64_data[0];
        for (size_t i = 1; i < arr->length; i++) {
            if (arr->f64_data[i] > m) m = arr->f64_data[i];
        }
        return (XTValue)xt_float_new(m);
    }
    
    XTValue max_val = (XTValue)arr->elements[0];
    double max_d = xt_to_double(max_val);
    
    for (size_t i = 1; i < arr->length; i++) {
        XTValue cur = (XTValue)arr->elements[i];
        double cur_d = xt_to_double(cur);
        if (cur_d > max_d) {
            max_d = cur_d;
            max_val = cur;
        }
    }
    xt_retain(max_val);
    return max_val;
}

XTValue xt_math_min(XTValue arr_val) {
    if (!XT_IS_REAL_PTR(arr_val) || ((XTObject*)arr_val)->type_id != XT_TYPE_ARRAY) return XT_FROM_INT(0);
    XTArray* arr = (XTArray*)arr_val;
    if (arr->length == 0) return XT_FROM_INT(0);
    if (arr->elem_kind == XT_ARRAY_KIND_F64) {
        double m = arr->f64_data[0];
        for (size_t i = 1; i < arr->length; i++) {
            if (arr->f64_data[i] < m) m = arr->f64_data[i];
        }
        return (XTValue)xt_float_new(m);
    }
    
    XTValue min_val = (XTValue)arr->elements[0];
    double min_d = xt_to_double(min_val);
    
    for (size_t i = 1; i < arr->length; i++) {
        XTValue cur = (XTValue)arr->elements[i];
        double cur_d = xt_to_double(cur);
        if (cur_d < min_d) {
            min_d = cur_d;
            min_val = cur;
        }
    }
    xt_retain(min_val);
    return min_val;
}

XTValue xt_math_pi() {
    return (XTValue)xt_float_new(3.14159265358979323846);
}

XTValue xt_math_e() {
    return (XTValue)xt_float_new(2.71828182845904523536);
}

static double xt_to_double(XTValue val) {
    if (XT_IS_INT(val)) return (double)XT_TO_INT(val);
    if (val == XT_TRUE) return 1.0;
    if (val == XT_FALSE) return 0.0;
    if (XT_IS_REAL_PTR(val)) {
        XTObject* obj = (XTObject*)val;
        if (obj->type_id == XT_TYPE_FLOAT) {
            return ((struct { XTObject h; double v; }*)val)->v;
        }
        if (obj->type_id == XT_TYPE_INT) {
            return (double)((XTInt*)val)->value;
        }
    }
    return 0.0;
}

XTValue xt_time_now() {
    return XT_FROM_INT((int64_t)time(NULL));
}

/**
 * @brief 高精度毫秒计时
 */
XTValue xt_time_ms() {
#ifdef _WIN32
    static int initialized = 0;
    static LARGE_INTEGER frequency;
    if (!initialized) { QueryPerformanceFrequency(&frequency); initialized = 1; }
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return XT_FROM_INT((int64_t)(counter.QuadPart * 1000 / frequency.QuadPart));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return XT_FROM_INT((int64_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
#endif
}

/**
 * @brief 高精度微秒计时 (亚微秒级显示)
 */
XTValue xt_time_micro() {
#ifdef _WIN32
    static int initialized = 0;
    static LARGE_INTEGER frequency;
    if (!initialized) { QueryPerformanceFrequency(&frequency); initialized = 1; }
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    // 使用微秒计算，并防止溢出
    return XT_FROM_INT((int64_t)(counter.QuadPart * 1000000 / frequency.QuadPart));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return XT_FROM_INT((int64_t)(ts.tv_sec * 1000000 + ts.tv_nsec / 1000));
#endif
}

XTValue xt_time_sleep(XTValue ms_val) {
    int64_t ms = xt_to_int(ms_val);
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep(ms * 1000);
#endif
    return XT_NULL;
}

/* issue #132:时.睡(时间, 单位?) —— 单位支持 "秒"/"毫秒"/"微秒"(缺省毫秒)。
   下三个函数供编译器 codegen 使用:因子查询、参数类型守卫、微秒级睡眠。
   Windows 无 usleep:按毫秒切片,亚毫秒只让出时间片(系统定时器粒度限制,文档写明)。 */
int64_t xt_sleep_unit_factor(XTValue unit) {
    if (!xt_is_real_ptr(unit) || ((XTObject*)unit)->type_id != XT_TYPE_STRING) {
        fprintf(stderr, "运行时错误: 时.睡 的单位必须是字符串 \"秒\"/\"毫秒\"/\"微秒\"\n");
        exit(1);
    }
    const char* s = ((XTString*)unit)->data;
    if (!s) s = "";
    if (strcmp(s, "秒") == 0) return 1000000;
    if (strcmp(s, "毫秒") == 0) return 1000;
    if (strcmp(s, "微秒") == 0) return 1;
    fprintf(stderr, "运行时错误: 时.睡 的单位不支持: %s(可用: 秒/毫秒/微秒)\n", s);
    exit(1);
}

void xt_sleep_bad_arg(XTValue v) {
    (void)v;
    fprintf(stderr, "运行时错误: 时.睡 的时间必须是整数(收到小数或对象)\n");
    fprintf(stderr, "  提示: 小数请先换算成整数并显式写单位,如 时.睡(300, \"毫秒\")\n");
    exit(1);
}

void xt_time_sleep_us_raw(int64_t us) {
    if (us < 0) us = 0;
#ifdef _WIN32
    if (us >= 1000) Sleep((DWORD)(us / 1000));
    else if (us > 0) Sleep(0);
#else
    while (us > 0) {
        useconds_t chunk = (us > 1000000) ? 1000000 : (useconds_t)us;
        usleep(chunk);
        us -= (int64_t)chunk;
    }
#endif
}

/* ==================== 批次一:核心支持库扩充 ==================== */

/* ---- 数学扩充(取符号/三角/反三角/对数/随机小数) ---- */

XTValue xt_math_sign(XTValue v) {
    double d = xt_f64_of(v);
    if (d > 0) return XT_FROM_INT(1);
    if (d < 0) return XT_FROM_INT(-1);
    return XT_FROM_INT(0);
}
XTValue xt_math_tan(XTValue v)  { return (XTValue)xt_float_new(tan(xt_f64_of(v))); }
XTValue xt_math_asin(XTValue v) { return (XTValue)xt_float_new(asin(xt_f64_of(v))); }
XTValue xt_math_acos(XTValue v) { return (XTValue)xt_float_new(acos(xt_f64_of(v))); }
XTValue xt_math_atan(XTValue v) { return (XTValue)xt_float_new(atan(xt_f64_of(v))); }
XTValue xt_math_log(XTValue v)  { return (XTValue)xt_float_new(log(xt_f64_of(v))); }
XTValue xt_math_exp(XTValue v)  { return (XTValue)xt_float_new(exp(xt_f64_of(v))); }
XTValue xt_math_random_float(XTValue unused) {
    (void)unused;
    return (XTValue)xt_float_new((double)rand() / ((double)RAND_MAX + 1.0));
}

/* ---- 时间日期结构化(本地时区,与易语言语义一致) ---- */

// 内部助手:字典写入 整 值键值对(键为 C 字符串;dict_set 会 retain,键份额随即释放)
static void _xt_dict_put_int(XTValue dict, const char* key, int64_t val) {
    XTValue k = (XTValue)xt_string_new(key);
    xt_dict_set(dict, k, (XTValue)XT_FROM_INT(val));
    xt_release(k);
}

// 时.部分(时间戳) → 字典 {年,月,日,时,分,秒,星期(1=周一..7=周日),年积日}
XTValue xt_time_parts(XTValue ts_val) {
    time_t t = (time_t)xt_to_int(ts_val);
    struct tm* tmv = localtime(&t);
    if (!tmv) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("时间戳无效"));
    XTValue d = (XTValue)xt_dict_new(0);
    _xt_dict_put_int(d, "年", tmv->tm_year + 1900);
    _xt_dict_put_int(d, "月", tmv->tm_mon + 1);
    _xt_dict_put_int(d, "日", tmv->tm_mday);
    _xt_dict_put_int(d, "时", tmv->tm_hour);
    _xt_dict_put_int(d, "分", tmv->tm_min);
    _xt_dict_put_int(d, "秒", tmv->tm_sec);
    int w = tmv->tm_wday; if (w == 0) w = 7;
    _xt_dict_put_int(d, "星期", w);
    _xt_dict_put_int(d, "年积日", tmv->tm_yday + 1);
    return d;
}

// 时.格式(时间戳, 格式串) → 文本(strftime 原样暴露,如 "%Y-%m-%d %H:%M:%S")
XTValue xt_time_format(XTValue ts_val, XTValue fmt_val) {
    if (!XT_IS_REAL_PTR(fmt_val) || ((XTObject*)fmt_val)->type_id != XT_TYPE_STRING) {
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("格式串无效"));
    }
    time_t t = (time_t)xt_to_int(ts_val);
    struct tm* tmv = localtime(&t);
    if (!tmv) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("时间戳无效"));
    char buf[256];
    size_t n = strftime(buf, sizeof(buf), ((XTString*)fmt_val)->data, tmv);
    if (n == 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("格式化失败(格式串为空或结果超长)"));
    return (XTValue)xt_result_new(1, (void*)xt_string_new(buf), NULL);
}

// 时.指定(年,月,日,时,分,秒) → Unix 时间戳(本地时区 mktime)
XTValue xt_time_make(XTValue y, XTValue mo, XTValue d, XTValue h, XTValue mi, XTValue s) {
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = (int)xt_to_int(y) - 1900;
    tmv.tm_mon  = (int)xt_to_int(mo) - 1;
    tmv.tm_mday = (int)xt_to_int(d);
    tmv.tm_hour = (int)xt_to_int(h);
    tmv.tm_min  = (int)xt_to_int(mi);
    tmv.tm_sec  = (int)xt_to_int(s);
    tmv.tm_isdst = -1;
    time_t t = mktime(&tmv);
    return XT_FROM_INT((int64_t)t);
}

// 时.间隔(t1, t2) → 秒差(小数,t1 - t2)
XTValue xt_time_diff(XTValue a, XTValue b) {
    time_t ta = (time_t)xt_to_int(a);
    time_t tb = (time_t)xt_to_int(b);
    return (XTValue)xt_float_new(difftime(ta, tb));
}

/* ---- 文件系统扩充(建删目录/复制/移动/尺寸/修改时间/改目录) ---- */

// 内部助手:取 XTString 路径,非法返回 NULL
static XTString* _xt_path_of(XTValue v) {
    if (!XT_IS_REAL_PTR(v)) return NULL;
    if (((XTObject*)v)->type_id != XT_TYPE_STRING) return NULL;
    return (XTString*)v;
}

XTValue xt_dir_make(XTValue path_val) {
    XTString* p = _xt_path_of(path_val);
    if (!p) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    int rc;
#ifdef _WIN32
    wchar_t* wp = xt_utf8_to_utf16(p->data);
    rc = wp ? _wmkdir(wp) : -1;
    free(wp);
#else
    rc = mkdir(p->data, 0755);
#endif
    if (rc != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("创建目录失败(已存在或无权)"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

XTValue xt_dir_remove(XTValue path_val) {
    XTString* p = _xt_path_of(path_val);
    if (!p) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    int rc;
#ifdef _WIN32
    wchar_t* wp = xt_utf8_to_utf16(p->data);
    rc = wp ? _wrmdir(wp) : -1;
    free(wp);
#else
    rc = rmdir(p->data);
#endif
    if (rc != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("删除目录失败(非空或不存在)"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

XTValue xt_dir_change(XTValue path_val) {
    XTString* p = _xt_path_of(path_val);
    if (!p) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    int rc;
#ifdef _WIN32
    wchar_t* wp = xt_utf8_to_utf16(p->data);
    rc = wp ? _wchdir(wp) : -1;
    free(wp);
#else
    rc = chdir(p->data);
#endif
    if (rc != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("改变目录失败"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

XTValue xt_file_copy(XTValue src_val, XTValue dst_val) {
    XTString* sp = _xt_path_of(src_val);
    XTString* dp = _xt_path_of(dst_val);
    if (!sp || !dp) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    FILE* in = NULL; FILE* out = NULL;
#ifdef _WIN32
    wchar_t* ws = xt_utf8_to_utf16(sp->data);
    wchar_t* wd = xt_utf8_to_utf16(dp->data);
    if (ws) in = _wfopen(ws, L"rb");
    if (wd) out = _wfopen(wd, L"wb");
    free(ws); free(wd);
#else
    in = fopen(sp->data, "rb");
    out = fopen(dp->data, "wb");
#endif
    if (!in) { if (out) fclose(out); return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法打开源文件")); }
    if (!out) { fclose(in); return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法创建目标文件")); }
    char buf[8192]; size_t n; int ioerr = 0;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ioerr = 1; break; }
    }
    fclose(in);
    if (fclose(out) != 0) ioerr = 1;
    if (ioerr) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("复制过程读写错误"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

XTValue xt_file_move(XTValue src_val, XTValue dst_val) {
    XTString* sp = _xt_path_of(src_val);
    XTString* dp = _xt_path_of(dst_val);
    if (!sp || !dp) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    int rc;
#ifdef _WIN32
    wchar_t* ws = xt_utf8_to_utf16(sp->data);
    wchar_t* wd = xt_utf8_to_utf16(dp->data);
    rc = (ws && wd) ? _wrename(ws, wd) : -1;
    free(ws); free(wd);
#else
    rc = rename(sp->data, dp->data);
#endif
    if (rc != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("移动/更名失败(跨盘移动请用 复制+删除)"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

// 内部助手:取文件 stat(UTF-8 路径感知),成功返 0
static int _xt_stat_path(XTString* p, int64_t* out_size, int64_t* out_mtime) {
#ifdef _WIN32
    struct _stat64 st;
    wchar_t* wp = xt_utf8_to_utf16(p->data);
    int rc = wp ? _wstat64(wp, &st) : -1;
    free(wp);
    if (rc != 0) return -1;
#else
    struct stat st;
    if (stat(p->data, &st) != 0) return -1;
#endif
    *out_size = (int64_t)st.st_size;
    *out_mtime = (int64_t)st.st_mtime;
    return 0;
}

XTValue xt_file_size(XTValue path_val) {
    XTString* p = _xt_path_of(path_val);
    if (!p) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    size_t elen = 0;
    if (xt_embed_lookup(p->data, NULL, &elen)) {
        return (XTValue)xt_result_new(1, (void*)XT_FROM_INT((int64_t)elen), NULL);
    }
    int64_t sz = 0, mt = 0;
    if (_xt_stat_path(p, &sz, &mt) != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法获取文件信息"));
    return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(sz), NULL);
}

XTValue xt_file_mtime(XTValue path_val) {
    XTString* p = _xt_path_of(path_val);
    if (!p) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径无效"));
    int64_t sz = 0, mt = 0;
    if (_xt_stat_path(p, &sz, &mt) != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法获取文件信息"));
    return (XTValue)xt_result_new(1, (void*)XT_FROM_INT(mt), NULL);
}

/* ---- 文本操作扩充(寻找/倒找/大小写/重复) ---- */

// 内部助手:UTF-8 字节偏移 → 逻辑字符位置
static int64_t _xt_byte_to_char_pos(const char* data, int64_t byte_pos) {
    int64_t cp = 0;
    for (int64_t i = 0; i < byte_pos; ) {
        unsigned char c = (unsigned char)data[i];
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else i += 1;
        cp++;
    }
    return cp;
}

// 串.寻找(子, 起始字符位置?) → 字符位置,找不到 -1
XTValue xt_string_find(XTValue s_val, XTValue sub_val, XTValue start_val) {
    XTString* s = _xt_path_of(s_val);
    XTString* sub = _xt_path_of(sub_val);
    if (!s || !sub) return XT_FROM_INT(-1);
    int64_t start_char = xt_to_int(start_val);
    // 字符位置 → 字节偏移(issue #80:按长度走,内嵌 NUL 不再截断)
    int64_t byte_off = 0, cc = 0;
    while ((size_t)byte_off < s->length && cc < start_char) {
        unsigned char c = (unsigned char)s->data[byte_off];
        byte_off += (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 1;
        cc++;
    }
    // 长度界 memcmp 扫描(原 strstr 遇 NUL 即停)
    if (sub->length == 0) return XT_FROM_INT(_xt_byte_to_char_pos(s->data, byte_off <= (int64_t)s->length ? byte_off : (int64_t)s->length));
    for (size_t i = (size_t)byte_off; i + sub->length <= s->length; i++) {
        if (memcmp(s->data + i, sub->data, sub->length) == 0) {
            return XT_FROM_INT(_xt_byte_to_char_pos(s->data, (int64_t)i));
        }
    }
    return XT_FROM_INT(-1);
}

// 串.倒找(子) → 最后一次出现的字符位置,找不到 -1
XTValue xt_string_rfind(XTValue s_val, XTValue sub_val) {
    XTString* s = _xt_path_of(s_val);
    XTString* sub = _xt_path_of(sub_val);
    if (!s || !sub) return XT_FROM_INT(-1);
    if (sub->length == 0) return XT_FROM_INT(xt_string_char_count((XTValue)s));
    if (sub->length > s->length) return XT_FROM_INT(-1);
    // 长度界 memcmp 反向扫描(issue #80:原 strstr 遇 NUL 即停)
    for (int64_t i = (int64_t)(s->length - sub->length); i >= 0; i--) {
        if (memcmp(s->data + i, sub->data, sub->length) == 0) {
            return XT_FROM_INT(_xt_byte_to_char_pos(s->data, i));
        }
    }
    return XT_FROM_INT(-1);
}

// 串.到大写() / 串.到小写() —— ASCII 大小写(中文等宽字符原样保留)
XTValue xt_string_upper(XTValue s_val) {
    XTString* s = _xt_path_of(s_val);
    if (!s) return (XTValue)xt_string_new("");
    XTString* r = xt_string_new(s->data);
    for (size_t i = 0; i < r->length; i++) {
        char c = r->data[i];
        if (c >= 'a' && c <= 'z') r->data[i] = (char)(c - 32);
    }
    return (XTValue)r;
}

XTValue xt_string_lower(XTValue s_val) {
    XTString* s = _xt_path_of(s_val);
    if (!s) return (XTValue)xt_string_new("");
    XTString* r = xt_string_new(s->data);
    for (size_t i = 0; i < r->length; i++) {
        char c = r->data[i];
        if (c >= 'A' && c <= 'Z') r->data[i] = (char)(c + 32);
    }
    return (XTValue)r;
}

// 串.重复(n) → 自身重复 n 次拼接(n<=0 返空串)
XTValue xt_string_repeat(XTValue s_val, XTValue n_val) {
    XTString* s = _xt_path_of(s_val);
    if (!s) return (XTValue)xt_string_new("");
    int64_t n = xt_to_int(n_val);
    if (n <= 0 || s->length == 0) return (XTValue)xt_string_new("");
    size_t total = s->length * (size_t)n;
    char* buf = (char*)malloc(total + 1);
    if (!buf) return (XTValue)xt_string_new("");
    for (int64_t i = 0; i < n; i++) memcpy(buf + i * (ptrdiff_t)s->length, s->data, s->length);
    buf[total] = '\0';
    XTString* r = xt_string_new_len(buf, total);
    free(buf);
    return (XTValue)r;
}

/* ==================== 批次二:流式文件读写(XTFile 句柄) ==================== */

// 内部助手:取 XTFile 句柄(未关闭),非法/已关闭返回 NULL
static XTFile* _xt_file_of(XTValue v) {
    if (!XT_IS_REAL_PTR(v)) return NULL;
    if (((XTObject*)v)->type_id != XT_TYPE_FILE) return NULL;
    XTFile* f = (XTFile*)v;
    if (f->closed || !f->fp) return NULL;
    return f;
}

// 文件.打开(路径, 模式) → 结果<句柄>;模式: "读"/"写"/"追加"/"读写"(不存在则失败)/"写读"(截断)
XTValue xt_file_open(XTValue path_val, XTValue mode_val) {
    XTString* p = _xt_path_of(path_val);
    XTString* m = _xt_path_of(mode_val);
    if (!p || !m) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("路径或模式无效"));
    const char* cmode = NULL;
    int readable = 0, writable = 0;
    if (strcmp(m->data, "读") == 0)        { cmode = "rb";  readable = 1; }
    else if (strcmp(m->data, "写") == 0)   { cmode = "wb";  writable = 1; }
    else if (strcmp(m->data, "追加") == 0) { cmode = "ab";  writable = 1; }
    else if (strcmp(m->data, "读写") == 0) { cmode = "r+b"; readable = 1; writable = 1; }
    else if (strcmp(m->data, "写读") == 0) { cmode = "w+b"; readable = 1; writable = 1; }
    else return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("模式无效(可用: 读/写/追加/读写/写读)"));
    FILE* fp = NULL;
#ifdef _WIN32
    wchar_t* wp = xt_utf8_to_utf16(p->data);
    wchar_t* wm = xt_utf8_to_utf16(cmode);
    if (wp && wm) fp = _wfopen(wp, wm);
    free(wp); free(wm);
#else
    fp = fopen(p->data, cmode);
#endif
    if (!fp) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法打开文件"));
    XTFile* f = (XTFile*)xt_malloc(sizeof(XTFile), XT_TYPE_FILE);
    f->fp = fp;
    f->readable = readable;
    f->writable = writable;
    f->closed = 0;
    return (XTValue)xt_result_new(1, (void*)f, NULL);
}

// 句柄.关闭() → 结果(幂等;句柄被 GC 回收时也会自动关闭)
XTValue xt_file_close(XTValue file_val) {
    if (!XT_IS_REAL_PTR(file_val) || ((XTObject*)file_val)->type_id != XT_TYPE_FILE) {
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("不是文件句柄"));
    }
    XTFile* f = (XTFile*)file_val;
    if (!f->closed && f->fp) { fclose(f->fp); f->fp = NULL; }
    f->closed = 1;
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

// 句柄.读一行() → 结果<字>(剥掉行尾 \r\n 或 \n);已到文件尾返 .成功=假,.错误="已到文件尾"
XTValue xt_file_read_line(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    if (!f->readable) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄不可读"));
    size_t cap = 256, len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内存不足"));
    int c;
    while ((c = fgetc(f->fp)) != EOF && c != '\n') {
        if (len + 1 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) { free(buf); return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内存不足")); }
            buf = nb;
        }
        buf[len++] = (char)c;
    }
    if (c == EOF && len == 0) {
        free(buf);
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("已到文件尾"));
    }
    // 剥行尾 \r
    if (len > 0 && buf[len - 1] == '\r') len--;
    XTString* r = xt_string_new_len(buf, len);
    free(buf);
    return (XTValue)xt_result_new(1, (void*)r, NULL);
}

// 句柄.读全部() → 结果<字>(当前位置到文件尾)
XTValue xt_file_read_all(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    if (!f->readable) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄不可读"));
    size_t cap = 4096, len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内存不足"));
    size_t n;
    while ((n = fread(buf + len, 1, cap - len, f->fp)) > 0) {
        len += n;
        if (len == cap) {
            cap *= 2;
            char* nb = (char*)realloc(buf, cap);
            if (!nb) { free(buf); return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内存不足")); }
            buf = nb;
        }
    }
    XTString* r = xt_string_new_len(buf, len);
    free(buf);
    return (XTValue)xt_result_new(1, (void*)r, NULL);
}

// 句柄.读字节(n) → 结果<字>(原始字节流,按长度构造,可含 NUL;短读即不足 n 亦正常返回)
XTValue xt_file_read_n(XTValue file_val, XTValue n_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    if (!f->readable) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄不可读"));
    int64_t want = xt_to_int(n_val);
    if (want < 0) want = 0;
    char* buf = (char*)malloc((size_t)want + 1);
    if (!buf) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内存不足"));
    size_t got = fread(buf, 1, (size_t)want, f->fp);
    XTString* r = xt_string_new_len(buf, got);
    free(buf);
    return (XTValue)xt_result_new(1, (void*)r, NULL);
}

// 句柄.写文本(内容) / 句柄.写行(内容) → 结果
static XTValue _xt_file_write_common(XTValue file_val, XTValue content_val, int with_lf) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    if (!f->writable) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄不可写"));
    XTString* s = _xt_path_of(content_val);
    if (!s) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("内容必须是字符串"));
    if (s->length > 0 && fwrite(s->data, 1, s->length, f->fp) != s->length) {
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("写入失败"));
    }
    if (with_lf && fputc('\n', f->fp) == EOF) {
        return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("写入失败"));
    }
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}
XTValue xt_file_write_text(XTValue file_val, XTValue content_val) { return _xt_file_write_common(file_val, content_val, 0); }
XTValue xt_file_write_line(XTValue file_val, XTValue content_val) { return _xt_file_write_common(file_val, content_val, 1); }

// 句柄.移动位置(偏移) → 结果(绝对位置,自文件首)
XTValue xt_file_seek(XTValue file_val, XTValue off_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    int64_t off = xt_to_int(off_val);
    if (off < 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("偏移不能为负"));
    if (fseek(f->fp, (long)off, SEEK_SET) != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("移动读写位置失败"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

// 句柄.到文件尾() → 结果
XTValue xt_file_seek_end(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    if (fseek(f->fp, 0, SEEK_END) != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("移动读写位置失败"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

// 句柄.取位置() → 结果<整>
XTValue xt_file_tell(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    long pos = ftell(f->fp);
    if (pos < 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("取读写位置失败"));
    return (XTValue)xt_result_new(1, (void*)XT_FROM_INT((int64_t)pos), NULL);
}

// 句柄.取长度() → 结果<整>(保持当前读写位置不变)
XTValue xt_file_length(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    long cur = ftell(f->fp);
    if (cur < 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("取文件长度失败"));
    if (fseek(f->fp, 0, SEEK_END) != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("取文件长度失败"));
    long end = ftell(f->fp);
    fseek(f->fp, cur, SEEK_SET);
    if (end < 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("取文件长度失败"));
    return (XTValue)xt_result_new(1, (void*)XT_FROM_INT((int64_t)end), NULL);
}

// 句柄.尾?() → 布尔(上次读已越过末尾,或位置已在长度处)
XTValue xt_file_eof(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return XT_TRUE;
    return feof(f->fp) ? XT_TRUE : XT_FALSE;
}

// 句柄.刷新() → 结果(冲刷写缓冲到磁盘)
XTValue xt_file_flush(XTValue file_val) {
    XTFile* f = _xt_file_of(file_val);
    if (!f) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("句柄无效或已关闭"));
    if (fflush(f->fp) != 0) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("刷新失败"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

/* ==================== 批次三:字节集扩展 + 数值格式化 ==================== */

// 内部助手:取 XTBytes,非法返回 NULL
static XTBytes* _xt_bytes_of(XTValue v) {
    if (!XT_IS_REAL_PTR(v)) return NULL;
    if (((XTObject*)v)->type_id != XT_TYPE_BYTES) return NULL;
    return (XTBytes*)v;
}

// 内部助手:按长度新建 XTBytes 并拷入数据
static XTBytes* _xt_bytes_from_raw(const uint8_t* data, size_t len) {
    XTBytes* b = (XTBytes*)xt_malloc(sizeof(XTBytes), XT_TYPE_BYTES);
    b->capacity = len > 0 ? len : 1;
    b->data = (uint8_t*)malloc(b->capacity);
    if (len > 0) memcpy(b->data, data, len);
    b->length = len;
    b->revision = 0;
    return b;
}

// 到字节集(字符串) → 字节集(拷入字符串的 UTF-8 字节)
XTValue xt_bytes_from_string(XTValue str_val) {
    XTString* s = _xt_path_of(str_val);
    if (!s) {
        fprintf(stderr, "运行时错误: 到字节集 收到非字符串输入\n");
        exit(1);
    }
    return (XTValue)_xt_bytes_from_raw((const uint8_t*)s->data, s->length);
}

// 字节集.长度(成员分派用) → 裸整数(与 xt_array_length/xt_dict_size 同 ABI,由调用方打标)
size_t xt_bytes_length(XTValue bytes_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    if (!b) return 0;
    return b->length;
}

// 字节集.截取(起, 止?) → 字节集(下标按字节,左闭右开;止缺省/越界到尾,起越界返空)
XTValue xt_bytes_slice(XTValue bytes_val, XTValue start_val, XTValue end_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    if (!b) return (XTValue)_xt_bytes_from_raw(NULL, 0);
    int64_t start = xt_to_int(start_val);
    int64_t end = xt_to_int(end_val);
    if (end < 0 || (size_t)end > b->length) end = (int64_t)b->length;
    if (start < 0) start = 0;
    if ((size_t)start > b->length) start = (int64_t)b->length;
    if (end < start) end = start;
    return (XTValue)_xt_bytes_from_raw(b->data + start, (size_t)(end - start));
}

// 字节预置(n)：长度 n、内容全 0；与 字节(n)（容量 n、长度 0）区分
XTValue xt_bytes_preset(XTValue length_val) {
    int64_t n = xt_to_int(length_val);
    if (n < 0) {
        fprintf(stderr, "运行时错误: 字节预置 的长度不能为负数\n");
        exit(1);
    }
    XTValue v = xt_bytes_new((size_t)n);
    XTBytes* b = (XTBytes*)v;
    b->length = (size_t)n;
    if (n > 0) memset(b->data, 0, (size_t)n);
    return v;
}

static XTBytesView* _xt_view_of(XTValue v) {
    if (!XT_IS_REAL_PTR(v)) return NULL;
    if (((XTObject*)v)->type_id != XT_TYPE_BYTES_VIEW) return NULL;
    return (XTBytesView*)v;
}

static XTBytesView* _xt_view_guard(XTValue v, const char* method) {
    XTBytesView* view = _xt_view_of(v);
    if (!view) {
        fprintf(stderr, "运行时错误: 方法 '%s' 的接收者不是字节视图\n", method);
        exit(1);
    }
    if (!view->source || view->source->revision != view->revision) {
        fprintf(stderr, "运行时错误: 字节视图已失效（源 字节 追加/清空/扩容后不能再访问）\n");
        fprintf(stderr, "  提示: 重新调用 源.视图(起, 止) 建视图；不要跨扩容持有旧视图。\n");
        exit(1);
    }
    return view;
}

// 源.视图(起, 止?)：零拷贝窗口；持有源引用
XTValue xt_bytes_view(XTValue bytes_val, XTValue start_val, XTValue end_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    if (!b) {
        fprintf(stderr, "运行时错误: 视图 的接收者不是字节集\n");
        exit(1);
    }
    int64_t start = xt_to_int(start_val);
    int64_t end = xt_to_int(end_val);
    if (end < 0 || (size_t)end > b->length) end = (int64_t)b->length;
    if (start < 0) start = 0;
    if ((size_t)start > b->length) start = (int64_t)b->length;
    if (end < start) end = start;
    XTBytesView* view = (XTBytesView*)xt_malloc(sizeof(XTBytesView), XT_TYPE_BYTES_VIEW);
    view->source = b;
    view->start = (size_t)start;
    view->length = (size_t)(end - start);
    view->revision = b->revision;
    xt_retain(bytes_val);
    return (XTValue)view;
}

XTValue xt_bytes_view_length(XTValue view_val) {
    return XT_FROM_INT((int64_t)_xt_view_guard(view_val, "长度")->length);
}

XTValue xt_bytes_view_get(XTValue view_val, XTValue index_val) {
    XTBytesView* view = _xt_view_guard(view_val, "取字节");
    int64_t i = xt_to_int(index_val);
    if (i < 0 || (size_t)i >= view->length) return XT_FROM_INT(-1);
    return XT_FROM_INT((int64_t)view->source->data[view->start + (size_t)i]);
}

XTValue xt_bytes_view_set(XTValue view_val, XTValue index_val, XTValue byte_val) {
    XTBytesView* view = _xt_view_guard(view_val, "写字节");
    int64_t i = xt_to_int(index_val);
    int64_t b = xt_to_int(byte_val);
    if (i < 0 || (size_t)i >= view->length || b < 0 || b > 255) return XT_FALSE;
    view->source->data[view->start + (size_t)i] = (uint8_t)b;
    return XT_TRUE;
}

XTValue xt_bytes_view_read_le(XTValue view_val, XTValue offset_val, XTValue width_val) {
    XTBytesView* view = _xt_view_guard(view_val, "读小端");
    int64_t off = xt_to_int(offset_val);
    int64_t width = xt_to_int(width_val);
    if (width < 1 || width > 8 || off < 0 || (uint64_t)off + (uint64_t)width > view->length) {
        return XT_FROM_INT(0);
    }
    uint64_t v = 0;
    for (int64_t i = 0; i < width; i++) {
        v |= (uint64_t)view->source->data[view->start + (size_t)off + (size_t)i] << (8 * i);
    }
    if (v > (uint64_t)4611686018427387903LL) {
        fprintf(stderr, "运行时错误: 读小端 %lld 字节的结果超出整可表示域 ±(2^62-1)\n", (long long)width);
        exit(1);
    }
    return XT_FROM_INT((int64_t)v);
}

XTValue xt_bytes_view_write_le(XTValue view_val, XTValue offset_val, XTValue value_val, XTValue width_val) {
    XTBytesView* view = _xt_view_guard(view_val, "写小端");
    int64_t off = xt_to_int(offset_val);
    int64_t width = xt_to_int(width_val);
    int64_t value = xt_to_int(value_val);
    if (width < 1 || width > 8 || off < 0 || (uint64_t)off + (uint64_t)width > view->length) {
        return XT_FALSE;
    }
    if (value < 0 || (width < 8 && (uint64_t)value >= (1ULL << (8 * width)))) {
        return XT_FALSE;
    }
    for (int64_t i = 0; i < width; i++) {
        view->source->data[view->start + (size_t)off + (size_t)i] =
            (uint8_t)((uint64_t)value >> (8 * i));
    }
    return XT_TRUE;
}

// 字节集.寻找(子字节集, 起始?) → 字节位置,找不到 -1
XTValue xt_bytes_find(XTValue bytes_val, XTValue sub_val, XTValue start_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    XTBytes* sub = _xt_bytes_of(sub_val);
    if (!b || !sub) return XT_FROM_INT(-1);
    int64_t start = xt_to_int(start_val);
    if (start < 0) start = 0;
    if (sub->length == 0) return XT_FROM_INT(start <= (int64_t)b->length ? start : (int64_t)b->length);
    for (size_t i = (size_t)start; i + sub->length <= b->length; i++) {
        if (memcmp(b->data + i, sub->data, sub->length) == 0) return XT_FROM_INT((int64_t)i);
    }
    return XT_FROM_INT(-1);
}

// 字节集.倒找(子字节集) → 最后出现位置,找不到 -1
XTValue xt_bytes_rfind(XTValue bytes_val, XTValue sub_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    XTBytes* sub = _xt_bytes_of(sub_val);
    if (!b || !sub) return XT_FROM_INT(-1);
    if (sub->length == 0) return XT_FROM_INT((int64_t)b->length);
    if (sub->length > b->length) return XT_FROM_INT(-1);
    for (int64_t i = (int64_t)(b->length - sub->length); i >= 0; i--) {
        if (memcmp(b->data + i, sub->data, sub->length) == 0) return XT_FROM_INT(i);
    }
    return XT_FROM_INT(-1);
}

// 字节集.替换(旧, 新) → 字节集(替换全部出现;旧为空集时原样返回)
XTValue xt_bytes_replace(XTValue bytes_val, XTValue old_val, XTValue new_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    XTBytes* oldb = _xt_bytes_of(old_val);
    XTBytes* newb = _xt_bytes_of(new_val);
    if (!b || !oldb || !newb) return (XTValue)_xt_bytes_from_raw(NULL, 0);
    if (oldb->length == 0) return (XTValue)_xt_bytes_from_raw(b->data, b->length);
    // 先数出现次数定容量
    size_t hits = 0;
    for (size_t i = 0; i + oldb->length <= b->length; ) {
        if (memcmp(b->data + i, oldb->data, oldb->length) == 0) { hits++; i += oldb->length; }
        else i++;
    }
    size_t new_len = b->length + hits * (newb->length - oldb->length);
    uint8_t* buf = (uint8_t*)malloc(new_len > 0 ? new_len : 1);
    size_t w = 0;
    for (size_t i = 0; i < b->length; ) {
        if (i + oldb->length <= b->length && memcmp(b->data + i, oldb->data, oldb->length) == 0) {
            memcpy(buf + w, newb->data, newb->length);
            w += newb->length;
            i += oldb->length;
        } else {
            buf[w++] = b->data[i++];
        }
    }
    XTBytes* r = _xt_bytes_from_raw(buf, new_len);
    free(buf);
    return (XTValue)r;
}

// 字节集.取字节(位置) → 整(0-255;越界 -1)
XTValue xt_bytes_get(XTValue bytes_val, XTValue idx_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    if (!b) return XT_FROM_INT(-1);
    int64_t i = xt_to_int(idx_val);
    if (i < 0 || (size_t)i >= b->length) return XT_FROM_INT(-1);
    return XT_FROM_INT((int64_t)b->data[i]);
}

// 字节集.写字节(位置, 值) → 布尔(就地写,越界/值域外返假)
XTValue xt_bytes_set(XTValue bytes_val, XTValue idx_val, XTValue val_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    if (!b) return XT_FALSE;
    int64_t i = xt_to_int(idx_val);
    int64_t v = xt_to_int(val_val);
    if (i < 0 || (size_t)i >= b->length) return XT_FALSE;
    if (v < 0 || v > 255) return XT_FALSE;
    b->data[i] = (uint8_t)v;
    return XT_TRUE;
}

// 字节集.到十六进制() → 字(大写连排,如 "E78E84";与字符串的 \XX 转义形态不同)
XTValue xt_bytes_to_hex(XTValue bytes_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    if (!b) return (XTValue)xt_string_new("");
    const char* hex = "0123456789ABCDEF";
    char* buf = (char*)malloc(b->length * 2 + 1);
    for (size_t i = 0; i < b->length; i++) {
        buf[i * 2] = hex[b->data[i] >> 4];
        buf[i * 2 + 1] = hex[b->data[i] & 0x0F];
    }
    XTString* r = xt_string_new_len(buf, b->length * 2);
    free(buf);
    return (XTValue)r;
}

// 字节集.分割(分隔字节值 0-255) → 数组<字节集>(保留空段,与字符串分割同风格)
XTValue xt_bytes_split(XTValue bytes_val, XTValue sep_val) {
    XTBytes* b = _xt_bytes_of(bytes_val);
    XTValue arr = (XTValue)xt_array_new(0);
    if (!b) return arr;
    int64_t sep = xt_to_int(sep_val);
    if (sep < 0 || sep > 255) return arr;
    uint8_t sb = (uint8_t)sep;
    size_t seg_start = 0;
    for (size_t i = 0; i <= b->length; i++) {
        if (i == b->length || b->data[i] == sb) {
            XTValue seg = (XTValue)_xt_bytes_from_raw(b->data + seg_start, i - seg_start);
            xt_array_append(arr, seg);
            xt_release(seg);
            seg_start = i + 1;
        }
    }
    return arr;
}

/* ---- 数值格式化 ---- */

// 数学.到十六进制(x) → 字(大写无前缀;负数前加 "-";小数先截断取整)
XTValue xt_math_to_hex(XTValue v) {
    int64_t n = xt_to_int(v);
    int neg = n < 0;
    uint64_t u = neg ? (uint64_t)(-(n + 1)) + 1 : (uint64_t)n;
    char tmp[24];
    snprintf(tmp, sizeof(tmp), "%s%llX", neg ? "-" : "", (unsigned long long)u);
    return (XTValue)xt_string_new(tmp);
}

// 数学.到八进制(x) → 字(无前缀;负数前加 "-")
XTValue xt_math_to_oct(XTValue v) {
    int64_t n = xt_to_int(v);
    int neg = n < 0;
    uint64_t u = neg ? (uint64_t)(-(n + 1)) + 1 : (uint64_t)n;
    char tmp[28];
    snprintf(tmp, sizeof(tmp), "%s%llo", neg ? "-" : "", (unsigned long long)u);
    return (XTValue)xt_string_new(tmp);
}

// 数学.千分位(x, 小数位) → 字(整数部分三位分节;小数位>=0 定长舍入)
XTValue xt_math_thousands(XTValue v, XTValue digits_val) {
    int64_t digits = xt_to_int(digits_val);
    if (digits < 0) digits = 0;
    if (digits > 9) digits = 9;
    char num[64];
    snprintf(num, sizeof(num), "%.*f", (int)digits, xt_f64_of(v));
    // 找小数点,整数部分插逗号
    char out[96];
    size_t w = 0;
    size_t i = 0;
    if (num[0] == '-') out[w++] = num[i++];
    size_t int_len = 0;
    while (num[i + int_len] && num[i + int_len] != '.') int_len++;
    for (size_t j = 0; j < int_len; j++) {
        if (j > 0 && (int_len - j) % 3 == 0) out[w++] = ',';
        out[w++] = num[i + j];
    }
    i += int_len;
    while (num[i]) out[w++] = num[i++];
    out[w] = '\0';
    return (XTValue)xt_string_new(out);
}

// 数学.到大写金额(x) → 字(中文大写人民币,如 "壹万贰仟叁佰肆拾伍元陆角柒分";无小数尾 "整")
XTValue xt_math_to_rmb(XTValue v) {
    static const char* digits_zh[] = {"零","壹","贰","叁","肆","伍","陆","柒","捌","玖"};
    static const char* small_units[] = {"", "拾", "佰", "仟"};
    static const char* big_units[] = {"", "万", "亿", "万亿"};
    double d = xt_f64_of(v);
    int neg = d < 0;
    if (neg) d = -d;
    // 先舍入到分,避免浮点尾巴(0.999 → 进位)
    int64_t total_fen = (int64_t)llround(d * 100.0);
    int64_t int_part = total_fen / 100;
    int jiao = (int)((total_fen % 100) / 10);
    int fen = (int)(total_fen % 10);
    char out[160];
    out[0] = '\0';
    if (neg && total_fen > 0) strcat(out, "负");
    if (int_part == 0) {
        strcat(out, "零元");
    } else {
        // 按 4 位分级(个级/万级/亿级/万亿级)
        int64_t groups[4];
        int g = 0;
        int64_t n = int_part;
        while (n > 0 && g < 4) { groups[g++] = n % 10000; n /= 10000; }
        int started = 0;      // 已产出更高位非零组
        int pending_zero = 0; // 组间待补"零"(低组 < 1000 且非全零)
        for (int gi = g - 1; gi >= 0; gi--) {
            int64_t gv = groups[gi];
            if (gv == 0) { if (started) pending_zero = 1; continue; }
            if (started && (pending_zero || gv < 1000)) strcat(out, "零");
            pending_zero = 0;
            // 组内渲染:仟佰拾 + 数字,零折叠,尾零略
            char seg[40];
            seg[0] = '\0';
            int zero_run = 0;
            for (int pos = 3; pos >= 0; pos--) {
                int64_t div = 1;
                for (int k = 0; k < pos; k++) div *= 10;
                int dig = (int)((gv / div) % 10);
                if (dig == 0) {
                    if (seg[0] != '\0') zero_run = 1;
                    continue;
                }
                if (zero_run) { strcat(seg, "零"); zero_run = 0; }
                strcat(seg, digits_zh[dig]);
                strcat(seg, small_units[pos]);
            }
            // 组内前导零(如 0020 → 零贰拾)由组间规则处理,seg 从首个非零起
            strcat(out, seg);
            strcat(out, big_units[gi]);
            started = 1;
        }
        strcat(out, "元");
    }
    if (jiao == 0 && fen == 0) {
        strcat(out, "整");
    } else {
        if (jiao > 0) { strcat(out, digits_zh[jiao]); strcat(out, "角"); }
        if (fen > 0) {
            // 角位为零但有分:整数部分非零时补"零"(1.05→壹元零伍分;0.05→零元伍分)
            if (jiao == 0 && int_part > 0) strcat(out, "零");
            strcat(out, digits_zh[fen]);
            strcat(out, "分");
        }
    }
    return (XTValue)xt_string_new(out);
}

/* ==================== 批次四:系统处理 ==================== */

#ifdef _WIN32
// 内部助手:UTF-16 → 新分配 UTF-8 字符串(调用方 free)
static char* _xt_utf16_to_utf8(const wchar_t* w) {
    if (!w) return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char* u8 = (char*)malloc((size_t)len);
    if (u8) WideCharToMultiByte(CP_UTF8, 0, w, -1, u8, len, NULL, NULL);
    return u8;
}
#endif

// 系统.运行(命令) → 布尔(启动即返,不等待;失败返假)
XTValue xt_sys_run(XTValue cmd_val) {
    XTString* cmd = _xt_path_of(cmd_val);
    if (!cmd) return XT_FALSE;
#ifdef _WIN32
    wchar_t* wcmd = xt_utf8_to_utf16(cmd->data);
    if (!wcmd) return XT_FALSE;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(wcmd);
    if (!ok) return XT_FALSE;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return XT_TRUE;
#else
    pid_t pid = fork();
    if (pid < 0) return XT_FALSE;
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd->data, (char*)NULL);
        _exit(127);
    }
    // 立即回收:对短命令防僵尸;长命令由 init 收养(非阻塞)
    int status;
    waitpid(pid, &status, WNOHANG);
    return XT_TRUE;
#endif
}

// 系统.取剪辑板文本() → 字(空/无文本返空串)
XTValue xt_sys_clipboard_get(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    if (!OpenClipboard(NULL)) return (XTValue)xt_string_new("");
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) { CloseClipboard(); return (XTValue)xt_string_new(""); }
    const wchar_t* w = (const wchar_t*)GlobalLock(h);
    char* u8 = w ? _xt_utf16_to_utf8(w) : NULL;
    if (w) GlobalUnlock(h);
    CloseClipboard();
    if (!u8) return (XTValue)xt_string_new("");
    XTString* r = xt_string_new(u8);
    free(u8);
    return (XTValue)r;
#else
    return (XTValue)xt_string_new("");
#endif
}

// 系统.置剪辑板文本(内容) → 布尔
XTValue xt_sys_clipboard_set(XTValue content_val) {
    XTString* s = _xt_path_of(content_val);
    if (!s) return XT_FALSE;
#ifdef _WIN32
    wchar_t* w = xt_utf8_to_utf16(s->data);
    if (!w) return XT_FALSE;
    size_t bytes = (wcslen(w) + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) { free(w); return XT_FALSE; }
    void* dst = GlobalLock(mem);
    memcpy(dst, w, bytes);
    GlobalUnlock(mem);
    free(w);
    if (!OpenClipboard(NULL)) { GlobalFree(mem); return XT_FALSE; }
    EmptyClipboard();
    HANDLE rc = SetClipboardData(CF_UNICODETEXT, mem);
    CloseClipboard();
    if (!rc) { GlobalFree(mem); return XT_FALSE; }
    return XT_TRUE;
#else
    return XT_FALSE;
#endif
}

// 系统.清除剪辑板() → 布尔
XTValue xt_sys_clipboard_clear(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    if (!OpenClipboard(NULL)) return XT_FALSE;
    EmptyClipboard();
    CloseClipboard();
    return XT_TRUE;
#else
    return XT_FALSE;
#endif
}

// 系统.取屏幕宽度() / 取屏幕高度() → 整(主显示器像素)
XTValue xt_sys_screen_w(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    return XT_FROM_INT((int64_t)GetSystemMetrics(SM_CXSCREEN));
#else
    return XT_FROM_INT(0);
#endif
}
XTValue xt_sys_screen_h(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    return XT_FROM_INT((int64_t)GetSystemMetrics(SM_CYSCREEN));
#else
    return XT_FROM_INT(0);
#endif
}

// 系统.取鼠标位置() → 字典 {x, y}(非 Windows 返 {-1,-1})
XTValue xt_sys_mouse_pos(XTValue unused) {
    (void)unused;
    int64_t x = -1, y = -1;
#ifdef _WIN32
    POINT pt;
    if (GetCursorPos(&pt)) { x = pt.x; y = pt.y; }
#endif
    XTValue d = (XTValue)xt_dict_new(0);
    _xt_dict_put_int(d, "x", x);
    _xt_dict_put_int(d, "y", y);
    return d;
}

// 系统.操作系统类别() → 字("windows"/"linux"/"macos")
XTValue xt_sys_os(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    return (XTValue)xt_string_new("windows");
#elif defined(__APPLE__)
    return (XTValue)xt_string_new("macos");
#else
    return (XTValue)xt_string_new("linux");
#endif
}

// 系统.取启动时间() → 整(操作系统自启动至今毫秒数)
XTValue xt_sys_boot_ms(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    return XT_FROM_INT((int64_t)GetTickCount64());
#else
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return XT_FROM_INT((int64_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000));
#endif
}

// 系统.鸣叫() → 空(蜂鸣提示音)
XTValue xt_sys_beep(XTValue unused) {
    (void)unused;
#ifdef _WIN32
    MessageBeep(MB_OK);
#else
    fputc('\a', stdout);
    fflush(stdout);
#endif
    return XT_NULL;
}

// 系统.信息框(内容, 标题) → 空(模态消息框,确定后返回)
XTValue xt_sys_msgbox(XTValue content_val, XTValue title_val) {
    XTString* content = _xt_path_of(content_val);
    XTString* title = _xt_path_of(title_val);
    if (!content) return XT_NULL;
#ifdef _WIN32
    wchar_t* wc = xt_utf8_to_utf16(content->data);
    wchar_t* wt = title ? xt_utf8_to_utf16(title->data) : NULL;
    MessageBoxW(NULL, wc ? wc : L"", wt ? wt : L"信息", MB_OK | MB_ICONINFORMATION);
    free(wc); free(wt);
#endif
    return XT_NULL;
}

/* ---- 配置项(INI,UTF-8 自解析,行为跨平台一致) ---- */

// 内部助手:读入整个文本文件(不存在返 NULL)
static char* _xt_read_text_file(const char* path) {
    FILE* f = NULL;
#ifdef _WIN32
    wchar_t* wp = xt_utf8_to_utf16(path);
    if (wp) f = _wfopen(wp, L"rb");
    free(wp);
#else
    f = fopen(path, "rb");
#endif
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    if (size < 0) { fclose(f); return NULL; }
    rewind(f);
    char* buf = (char*)malloc((size_t)size + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

// 内部助手:行推进——取 [p,行尾) 一行(尾不含 \r\n),返回下一行起点
static const char* _xt_ini_next_line(const char* p, const char** line_end) {
    const char* e = p;
    while (*e && *e != '\n') e++;
    const char* le = e;
    if (le > p && le[-1] == '\r') le--;
    *line_end = le;
    return *e == '\n' ? e + 1 : e;
}

// 内部助手:行内容字面量相等(长度感知)
static int _xt_line_eq(const char* p, const char* e, const char* lit) {
    size_t n = strlen(lit);
    return (size_t)(e - p) == n && memcmp(p, lit, n) == 0;
}

// 系统.读配置项(文件, 节, 键, 缺省) → 字(未中返缺省)
XTValue xt_ini_read(XTValue path_val, XTValue sec_val, XTValue key_val, XTValue def_val) {
    XTString* path = _xt_path_of(path_val);
    XTString* sec = _xt_path_of(sec_val);
    XTString* key = _xt_path_of(key_val);
    XTString* def = _xt_path_of(def_val);
    if (!path || !sec || !key) {
        if (def) { xt_retain((XTValue)def); return (XTValue)def; }
        return (XTValue)xt_string_new("");
    }
    char* text = _xt_read_text_file(path->data);
    if (!text) {
        if (def) { xt_retain((XTValue)def); return (XTValue)def; }
        return (XTValue)xt_string_new("");
    }
    char sec_head[260];
    snprintf(sec_head, sizeof(sec_head), "[%s]", sec->data);
    int in_sec = 0;
    XTString* found = NULL;
    const char* p = text;
    while (*p) {
        const char* le;
        const char* next = _xt_ini_next_line(p, &le);
        if (le > p && p[0] == '[') {
            in_sec = _xt_line_eq(p, le, sec_head);
        } else if (in_sec) {
            // 键=值(键两侧空白容忍,值原样保留)
            const char* eq = p;
            while (eq < le && *eq != '=') eq++;
            if (eq < le) {
                const char* kend = eq;
                while (kend > p && (kend[-1] == ' ' || kend[-1] == '\t')) kend--;
                if (_xt_line_eq(p, kend, key->data)) {
                    const char* vstart = eq + 1;
                    while (vstart < le && (*vstart == ' ' || *vstart == '\t')) vstart++;
                    found = xt_string_new_len(vstart, (size_t)(le - vstart));
                    break;
                }
            }
        }
        p = next;
    }
    free(text);
    if (found) return (XTValue)found;
    if (def) { xt_retain((XTValue)def); return (XTValue)def; }
    return (XTValue)xt_string_new("");
}

// 系统.写配置项(文件, 节, 键, 值) → 结果<布尔>(存在则改,不存在则补;节不存在则新建)
XTValue xt_ini_write(XTValue path_val, XTValue sec_val, XTValue key_val, XTValue val_val) {
    XTString* path = _xt_path_of(path_val);
    XTString* sec = _xt_path_of(sec_val);
    XTString* key = _xt_path_of(key_val);
    XTString* val = _xt_path_of(val_val);
    if (!path || !sec || !key || !val) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("参数无效"));
    char sec_head[260];
    snprintf(sec_head, sizeof(sec_head), "[%s]", sec->data);
    char* text = _xt_read_text_file(path->data);
    if (!text) text = strdup("");
    // 定位:节区间 [sec_start, sec_end);键行区间 [key_start, key_end)
    const char* p = text;
    const char* sec_start = NULL;
    const char* sec_end = NULL;
    const char* key_start = NULL;
    const char* key_end = NULL;
    int in_sec = 0;
    while (*p) {
        const char* le;
        const char* next = _xt_ini_next_line(p, &le);
        if (le > p && p[0] == '[') {
            if (in_sec && !sec_end) sec_end = p;
            in_sec = _xt_line_eq(p, le, sec_head);
            if (in_sec) sec_start = next;
        } else if (in_sec && !key_start) {
            const char* eq = p;
            while (eq < le && *eq != '=') eq++;
            if (eq < le) {
                const char* kend = eq;
                while (kend > p && (kend[-1] == ' ' || kend[-1] == '\t')) kend--;
                if (_xt_line_eq(p, kend, key->data)) { key_start = p; key_end = next; }
            }
        }
        p = next;
    }
    if (in_sec && !sec_end) sec_end = p;
    // 新行文本
    size_t kv_cap = strlen(key->data) + val->length + 3;
    char* kv = (char*)malloc(kv_cap);
    snprintf(kv, kv_cap, "%s=%s\n", key->data, val->data);
    size_t old_len = strlen(text);
    char* out = (char*)malloc(old_len + kv_cap + strlen(sec_head) + 8);
    out[0] = '\0';
    if (key_start) {
        // 替换键行
        memcpy(out, text, (size_t)(key_start - text));
        out[key_start - text] = '\0';
        strcat(out, kv);
        strcat(out, key_end);
    } else if (sec_start) {
        // 节内追加(插到节区间末尾)
        memcpy(out, text, (size_t)(sec_end - text));
        out[sec_end - text] = '\0';
        strcat(out, kv);
        strcat(out, sec_end);
    } else {
        // 新建节
        strcat(out, text);
        size_t L = strlen(out);
        if (L > 0 && out[L - 1] != '\n') strcat(out, "\n");
        strcat(out, sec_head);
        strcat(out, "\n");
        strcat(out, kv);
    }
    free(kv);
    FILE* f = NULL;
#ifdef _WIN32
    wchar_t* wp = xt_utf8_to_utf16(path->data);
    if (wp) f = _wfopen(wp, L"wb");
    free(wp);
#else
    f = fopen(path->data, "wb");
#endif
    if (!f) { free(text); free(out); return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("无法写入配置文件")); }
    size_t out_len = strlen(out);
    size_t wn = fwrite(out, 1, out_len, f);
    int ioerr = (wn != out_len) || (fclose(f) != 0);
    free(text); free(out);
    if (ioerr) return (XTValue)xt_result_new(0, NULL, (void*)xt_string_new("写入配置文件失败"));
    return (XTValue)xt_result_new(1, (void*)XT_TRUE, NULL);
}

/**
 * @brief 字符串分割 (字面子串切分,同 Python split:保留空段,分隔符按整体字面匹配)
 */
XTValue xt_string_split(XTValue str_val, XTValue sep_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "分割");
    xt_string_guard(sep_val, "分割 分隔符");
    XTString* s = (XTString*)str_val;
    XTString* sep = (XTString*)sep_val;
    XTValue arr = xt_array_new(4);

    if (!sep || sep->length == 0) {
        // 如果分隔符为空字符串，则按逻辑字符拆分
        int64_t char_count = XT_TO_INT(xt_string_char_count(str_val));
        for (int64_t i = 0; i < char_count; i++) {
            XTValue c = xt_string_get_char(str_val, i);
            xt_array_append(arr, c);
            xt_release(c);
        }
        return arr;
    }

    const char* data = s->data;
    size_t dlen = (size_t)s->length;
    size_t slen = (size_t)sep->length;
    size_t start = 0, i = 0;
    while (i + slen <= dlen) {
        if (memcmp(data + i, sep->data, slen) == 0) {
            XTValue part = (XTValue)xt_string_new_len(data + start, i - start);
            xt_array_append(arr, part);
            xt_release(part);
            i += slen;
            start = i;
        } else {
            i++;
        }
    }
    // 尾段(可为空)也入列
    XTValue tail = (XTValue)xt_string_new_len(data + start, dlen - start);
    xt_array_append(arr, tail);
    xt_release(tail);
    return arr;
}

/**
 * @brief 字符串简单替换 (目前仅支持首个匹配项)
 */
XTValue xt_string_replace(XTValue str_val, XTValue old_val, XTValue new_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "替换");
    xt_string_guard(old_val, "替换 旧串");
    xt_string_guard(new_val, "替换 新串");
    XTString* s = (XTString*)str_val;
    XTString* old_s = (XTString*)old_val;
    XTString* new_s = (XTString*)new_val;
    if (old_s->length == 0) { xt_retain(str_val); return str_val; }

    // 统计匹配次数
    size_t count = 0;
    const char* scan = s->data;
    while ((scan = strstr(scan, old_s->data)) != NULL) { count++; scan += old_s->length; }
    if (count == 0) { xt_retain(str_val); return str_val; }

    // 一次分配，全部替换
    size_t total_len = s->length + count * (new_s->length - old_s->length);
    char* buf = (char*)malloc(total_len + 1);
    if (!buf) return XT_NULL;

    const char* src = s->data;
    char* dst = buf;
    while (1) {
        const char* pos = strstr(src, old_s->data);
        if (!pos) { size_t rem = s->length - (size_t)(src - s->data); memcpy(dst, src, rem); dst += rem; break; }
        size_t pre = (size_t)(pos - src);
        memcpy(dst, src, pre); dst += pre;
        memcpy(dst, new_s->data, new_s->length); dst += new_s->length;
        src = pos + old_s->length;
    }
    buf[total_len] = '\0';
    XTString* res = xt_string_new_len(buf, total_len);
    free(buf); return (XTValue)res;
}

/**
 * @brief 字符串方法:去首尾空格() / 去首空格() / 去尾空格()
 *
 * 语义:按 ASCII 空白字符(空格 \t \n \r \f \v)剥离空白;中间空白不动。
 *   · 去首尾空格() —— 两端都剥(Python str.strip() 同口径)
 *   · 去首空格()   —— 只剥左侧(str.lstrip())
 *   · 去尾空格()   —— 只剥右侧(str.rstrip())
 * 与 修剪()(解释器里的旧名,Go 侧 strings.TrimSpace 语义)同一件事,但编译器链路此前
 * 完全没有这三个方法:解释器有、XTC/GSC 都没有 → 同一份代码两条链路行为不一致。
 * 为何不做 Unicode 全角空白:被判定的字节都 < 0x80,而 UTF-8 多字节序列的每个字节均
 * ≥ 0x80,故按字节扫描不会切坏多字节字符;要支持全角空格(U+3000)需解码 UTF-8,
 * 属另一档需求,这里明确只认 ASCII 空白。
 * 返回新串;空串与无空白可剥时走 xt_string_new("") / retain 原串两条短路。
 * 接收者非字符串时由 xt_string_guard 明确报错退出(与 替换/分割 同一纪律)。
 */
static const char* xt_trim_left_bound(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v')) p++;
    return p;
}

static const char* xt_trim_right_bound(const char* begin, const char* end) {
    while (end > begin && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r' || end[-1] == '\f' || end[-1] == '\v')) end--;
    return end;
}

XTValue xt_string_trim(XTValue str_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "去首尾空格");
    XTString* s = (XTString*)str_val;
    const char* begin = s->data;
    const char* end = s->data + s->length;
    const char* l = xt_trim_left_bound(begin, end);
    const char* r = xt_trim_right_bound(l, end);
    if (l == begin && r == end) { xt_retain(str_val); return str_val; }   // 无可剥:原串复用
    return (XTValue)xt_string_new_len(l, (size_t)(r - l));
}

XTValue xt_string_trim_start(XTValue str_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "去首空格");
    XTString* s = (XTString*)str_val;
    const char* begin = s->data;
    const char* end = s->data + s->length;
    const char* l = xt_trim_left_bound(begin, end);
    if (l == begin) { xt_retain(str_val); return str_val; }
    return (XTValue)xt_string_new_len(l, (size_t)(end - l));
}

XTValue xt_string_trim_end(XTValue str_val) {
    if (str_val == XT_NULL) return XT_NULL;
    xt_string_guard(str_val, "去尾空格");
    XTString* s = (XTString*)str_val;
    const char* begin = s->data;
    const char* end = s->data + s->length;
    const char* r = xt_trim_right_bound(begin, end);
    if (r == end) { xt_retain(str_val); return str_val; }
    return (XTValue)xt_string_new_len(begin, (size_t)(r - begin));
}

/**
 * @brief JSON 序列化 (递归实现)
 *
 * v1 契约(issue #145/#147,详见 GUIDE/关键字/化.md):
 * · 小数(XTFloat/REAL)输出为合法 JSON 数字,采用**最短可往返**表示(有效数字上界 17 位,
 *   等价于 %.17g 上界):先用 1~17 位精度找能经 strtod 还原为同一 double 的最短串,
 *   例如 3.14 → "3.14"、0.1 → "0.1";整数值补 ".0"(1.0 → "1.0"),避免 解 回来变 整;
 * · NaN/±Inf 在 JSON 里没有字面量,明确报错退出,绝不产出非法 JSON;
 * · 整 仍按 i64 十进制精确输出(大整数不转 double);
 * · 键序由哈希表桶序决定(不保证书写顺序);同一对象在未修改前提下多次序列化字节稳定。
 */

// issue #145:JSON 数字格式化。返回 1=成功写入 buf;0=非有限值(调用方 fail-loud)。
static int xt_json_format_double(double v, char* buf, size_t cap) {
    if (!isfinite(v)) return 0;
    // 整数值:走定点短路径并补 ".0"。|v| ≤ 2^53 时才保证定点输出可精确还原该 double。
    if (v == floor(v) && fabs(v) <= 9007199254740992.0) {
        int n = snprintf(buf, cap, "%.0f", v);
        if (n < 0 || (size_t)n + 3 > cap) return 0;
        buf[n] = '.'; buf[n + 1] = '0'; buf[n + 2] = '\0';
        return 1;
    }
    // 非整数值:精度 1→17 递增,取第一个能经 strtod 精确还原的最短表示。
    // 17 位有效数字足以对任意 double 往返(C 标准 DBL_DECIMAL_DIG / serde_json 同口径)。
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, cap, "%.*g", prec, v);
        char* end = NULL;
        double back = strtod(buf, &end);
        if (end && *end == '\0' && back == v) return 1;
    }
    return 0;
}

// issue #148:型实例在运行时就是字典(xuantie_compiler 编译实例化:xt_dict_new + __类型__
// + 属性 + 全部方法以 XT_TYPE_FUNCTION 对象存同一字典)。序列化契约定为「纯字段快照」:
// 字典里的函数值(方法/构造器)不是数据,跳过整个键值对,不得落 "object" 兜底脏键。
// 数组元素位置的函数值无法跳过索引,按 null 序列化(见 default 分支)。
static int xt_json_value_unserializable(XTValue v) {
    return xt_is_real_ptr(v) && ((XTObject*)v)->type_id == XT_TYPE_FUNCTION;
}

XTString* xt_json_serialize(XTValue val) {
    if (XT_IS_INT(val)) return xt_int_to_string(XT_TO_INT(val));
    if (val == XT_TRUE) return xt_string_new("true");
    if (val == XT_FALSE) return xt_string_new("false");
    if (val == XT_NULL) return xt_string_new("null");
    if (!XT_IS_REAL_PTR(val)) return xt_string_new("\"illegal\"");

    XTObject* header = (XTObject*)val;
    switch (header->type_id) {
        case XT_TYPE_STRING: {
            XTString* s = (XTString*)val;
            // 计算转义后大小：最坏情况每个字符都需要转义为 \uXXXX (6 bytes)
            size_t esc_max = s->length * 6 + 3;
            char* buf = malloc(esc_max);
            if (!buf) return xt_string_new("\"\"");
            size_t w = 0;
            buf[w++] = '"';
            for (size_t i = 0; i < s->length; i++) {
                char c = s->data[i];
                switch (c) {
                    case '"':  buf[w++] = '\\'; buf[w++] = '"'; break;
                    case '\\': buf[w++] = '\\'; buf[w++] = '\\'; break;
                    case '\n': buf[w++] = '\\'; buf[w++] = 'n'; break;
                    case '\r': buf[w++] = '\\'; buf[w++] = 'r'; break;
                    case '\t': buf[w++] = '\\'; buf[w++] = 't'; break;
                    case '\b': buf[w++] = '\\'; buf[w++] = 'b'; break;
                    case '\f': buf[w++] = '\\'; buf[w++] = 'f'; break;
                    default:
                        if ((unsigned char)c < 0x20) {
                            w += sprintf(buf + w, "\\u%04x", (unsigned char)c);
                        } else {
                            buf[w++] = c;
                        }
                        break;
                }
            }
            buf[w++] = '"';
            buf[w] = '\0';
            XTString* res = xt_string_new_len(buf, w);
            free(buf); return res;
        }
        case XT_TYPE_FLOAT: {
            // issue #145:小数输出合法 JSON 数字(旧实现落入 default 输出 "object")
            double fv = ((struct { XTObject header; double value; }*)val)->value;
            char nbuf[64];
            if (!xt_json_format_double(fv, nbuf, sizeof(nbuf))) {
                fprintf(stderr,
                        "[玄铁运行时错误] 化(): 非有限小数(NaN 或 ±Inf)不能表示为 JSON 数字\n"
                        "  JSON 规范没有 NaN/Infinity 字面量;本实现选择显式报错,不产出非法 JSON。\n");
                exit(1);
            }
            return xt_string_new(nbuf);
        }
        case XT_TYPE_ARRAY: {
            XTArray* arr = (XTArray*)val;
            XTString* res = xt_string_new("[");
            for (size_t i = 0; i < arr->length; i++) {
                XTValue elem = (arr->elem_kind == XT_ARRAY_KIND_F64)
                    ? (XTValue)xt_float_new(arr->f64_data[i])
                    : (XTValue)arr->elements[i];
                XTString* item = xt_json_serialize(elem);
                if (arr->elem_kind == XT_ARRAY_KIND_F64) xt_release(elem);
                XTString* temp = xt_string_concat(res, item);
                xt_release((XTValue)res); xt_release((XTValue)item); res = temp;
                if (i < arr->length - 1) {
                    temp = xt_string_concat(res, xt_string_new(", "));
                    xt_release((XTValue)res); res = temp;
                }
            }
            XTString* suffix = xt_string_new("]");
            XTString* final_res = xt_string_concat(res, suffix);
            xt_release((XTValue)res); xt_release((XTValue)suffix); return final_res;
        }
        case XT_TYPE_DICT: {
            XTDict* dict = (XTDict*)val;
            XTString* res = xt_string_new("{");
            int first = 1;
            for (size_t i = 0; i < dict->capacity; i++) {
                XTDictEntry* entry = dict->buckets[i];
                while (entry) {
                    // issue #148:方法/构造器等函数值不入序列化输出
                    if (xt_json_value_unserializable(entry->value)) { entry = entry->next; continue; }
                    if (!first) {
                        XTString* comma = xt_string_new(", ");
                        XTString* temp = xt_string_concat(res, comma);
                        xt_release((XTValue)res); xt_release((XTValue)comma); res = temp;
                    }
                    XTString* key = xt_json_serialize(entry->key);
                    XTString* colon = xt_string_new(": ");
                    XTString* val_str = xt_json_serialize(entry->value);
                    XTString* temp1 = xt_string_concat(res, key);
                    XTString* temp2 = xt_string_concat(temp1, colon);
                    XTString* temp3 = xt_string_concat(temp2, val_str);
                    xt_release((XTValue)res); xt_release((XTValue)key); xt_release((XTValue)colon);
                    xt_release((XTValue)val_str); xt_release((XTValue)temp1); xt_release((XTValue)temp2);
                    res = temp3; first = 0; entry = entry->next;
                }
            }
            XTString* suffix = xt_string_new("}");
            XTString* final_res = xt_string_concat(res, suffix);
            xt_release((XTValue)res); xt_release((XTValue)suffix); return final_res;
        }
        // issue #148:函数值不可序列化(数组元素需占位,用 null;字典键值对在 dict 分支跳过)
        case XT_TYPE_FUNCTION: return xt_string_new("null");
        default: return xt_string_new("\"object\"");
    }
}

// issue #116:化(值, "缩进") —— 缩进美化输出(对照 serde_json to_string_pretty)。
// 标量复用紧凑序列化;容器逐层换行 + 每层两空格缩进。
static XTString* xt_json_indent_unit(int depth) {
    XTString* s = xt_string_new("");
    for (int i = 0; i < depth * 2; i++) {
        XTString* t = xt_string_concat(s, xt_string_new(" "));
        xt_release((XTValue)s); s = t;
    }
    return s;
}

static XTString* xt_json_serialize_indent(XTValue val, int depth) {
    if (!XT_IS_REAL_PTR(val)) return xt_json_serialize(val);
    int tid = ((XTObject*)val)->type_id;
    if (tid != XT_TYPE_ARRAY && tid != XT_TYPE_DICT) return xt_json_serialize(val);
    int isArr = tid == XT_TYPE_ARRAY;
    int count = 0;
    if (isArr) {
        count = (int)((XTArray*)val)->length;
    } else {
        XTDict* d = (XTDict*)val;
        // issue #148:函数值键值对不参与输出,计数与换行/逗号按「实际输出条目」算
        for (size_t i = 0; i < d->capacity; i++)
            for (XTDictEntry* e = d->buckets[i]; e; e = e->next)
                if (!xt_json_value_unserializable(e->value)) count++;
    }
    if (count == 0) return xt_string_new(isArr ? "[]" : "{}");

    XTString* res = xt_string_new(isArr ? "[" : "{");
    res = xt_string_concat(res, xt_string_new("\n"));
    int idx = 0;
    if (isArr) {
        XTArray* arr = (XTArray*)val;
        for (size_t i = 0; i < arr->length; i++, idx++) {
            XTString* ind = xt_json_indent_unit(depth + 1);
            XTValue elem = (arr->elem_kind == XT_ARRAY_KIND_F64)
                ? (XTValue)xt_float_new(arr->f64_data[i])
                : (XTValue)arr->elements[i];
            XTString* item = xt_json_serialize_indent(elem, depth + 1);
            if (arr->elem_kind == XT_ARRAY_KIND_F64) xt_release(elem);
            res = xt_string_concat(res, ind);
            res = xt_string_concat(res, item);
            res = xt_string_concat(res, xt_string_new(idx + 1 < count ? ",\n" : "\n"));
            xt_release((XTValue)ind); xt_release((XTValue)item);
        }
    } else {
        XTDict* d = (XTDict*)val;
        for (size_t i = 0; i < d->capacity; i++) {
            for (XTDictEntry* e = d->buckets[i]; e; e = e->next) {
                // issue #148:方法/构造器函数值不入快照
                if (xt_json_value_unserializable(e->value)) continue;
                XTString* ind = xt_json_indent_unit(depth + 1);
                XTString* key = xt_json_serialize(e->key);
                XTString* vs = xt_json_serialize_indent(e->value, depth + 1);
                res = xt_string_concat(res, ind);
                res = xt_string_concat(res, key);
                res = xt_string_concat(res, xt_string_new(": "));
                res = xt_string_concat(res, vs);
                res = xt_string_concat(res, xt_string_new(idx + 1 < count ? ",\n" : "\n"));
                xt_release((XTValue)ind); xt_release((XTValue)key); xt_release((XTValue)vs);
                idx++;
            }
        }
    }
    XTString* closeInd = xt_json_indent_unit(depth);
    res = xt_string_concat(res, closeInd);
    xt_release((XTValue)closeInd);
    res = xt_string_concat(res, xt_string_new(isArr ? "]" : "}"));
    return res;
}

XTString* xt_json_serialize_pretty(XTValue val) { return xt_json_serialize_indent(val, 0); }

XTValue xt_json_serialize_with(XTValue val, XTValue opt) {
    if (opt == XT_NULL) return (XTValue)xt_json_serialize(val);
    if (xt_is_real_ptr(opt) && ((XTObject*)opt)->type_id == XT_TYPE_STRING) {
        XTString* os = (XTString*)opt;
        if (os->data && strcmp(os->data, "缩进") == 0) return (XTValue)xt_json_serialize_pretty(val);
    }
    fprintf(stderr, "运行时错误: 化 的第二个参数只支持字符串 \"缩进\"\n");
    exit(1);
}


/**
 * @brief 递归下降 JSON 反序列化器 (支持对象/数组/嵌套)
 */

// --- JSON 递归下降解析器 ---
//
// 失败三态契约(issue #145/#146,详见 GUIDE/关键字/解.md):
//   · 解(文本)                      —— 兼容契约:空串 / 非法 JSON / JSON null 一律返回 空;
//   · 试解(文本) / xt_json_try_deserialize(文本) —— 返回 结果:成功 .成功=真/.值=解析值;
//     失败 .成功=假/.错误=明确原因("空输入"/"非法 JSON"/"数值越界")。
//   合法 null 是**成功**,.值 为 空——这是与失败唯一可靠的区分方式。
// 解析器内部以返回状态上报错误,不用 XT_NULL 兼作失败哨兵(null 本身是合法值)。
// JSON 浮点:token 含 . / e / E 时走 strtod 保真(旧实现 atoll 截断,issue #145);
// 纯整数 token 仍走 i64 精确解析(大整数不转 double);溢出成非有限值 = 整份失败。

static void json_skip_ws(const char** p) {
    while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') (*p)++;
}

// 解析状态(线程局部:解/试解 可被多个异步任务并发调用,状态不得跨线程串扰)。
// 入口清零;首个失败原因粘滞保存,供 xt_json_try_deserialize 组装 .错误 文案。
#define JSON_PARSE_OK      0  // 成功
#define JSON_PARSE_SYNTAX  1  // 非法 JSON(语法错误/尾部多余内容)
#define JSON_PARSE_RANGE   2  // 数值越界(整域 ±(2^62-1) / double 溢出)
#define JSON_PARSE_EMPTY   3  // 空输入(空串,或仅含 BOM/空白)

#if defined(_MSC_VER)
static __declspec(thread) int g_json_parse_status = JSON_PARSE_OK;
static __declspec(thread) size_t g_json_parse_err_pos = 0;
static __declspec(thread) const char* g_json_parse_base = NULL;
static __declspec(thread) char g_json_parse_err_detail[192];
static __declspec(thread) int g_json_parse_quiet = 0;
#else
static __thread int g_json_parse_status = JSON_PARSE_OK;
static __thread size_t g_json_parse_err_pos = 0;
static __thread const char* g_json_parse_base = NULL;
static __thread char g_json_parse_err_detail[192];
static __thread int g_json_parse_quiet = 0;
#endif

// 记录首个失败(位置按原文偏移;detail 可为 NULL)。
static void json_set_failure(int status, const char* at, const char* detail) {
    if (g_json_parse_status != JSON_PARSE_OK) return;
    g_json_parse_status = status;
    g_json_parse_err_pos = (g_json_parse_base && at && at > g_json_parse_base)
                         ? (size_t)(at - g_json_parse_base) : 0;
    if (detail) {
        snprintf(g_json_parse_err_detail, sizeof(g_json_parse_err_detail), "%s", detail);
    } else {
        g_json_parse_err_detail[0] = '\0';
    }
}

// 数值越界诊断:解() 保留旧行为(stderr 一行诊断,基线 192 钉住);试解 静默,
// 原因经 .错误 返回(quiet=1),避免 API 调用在 stderr 留噪声。
static void json_range_failure(const char* at, const char* detail) {
    if (!g_json_parse_quiet) {
        fprintf(stderr, "[玄铁运行时错误] 解(): %s\n", detail);
    }
    json_set_failure(JSON_PARSE_RANGE, at, detail);
}

static int json_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static XTValue json_parse_value(const char** p);

static XTString* json_parse_string(const char** p) {
    if (**p != '"') {
        json_set_failure(JSON_PARSE_SYNTAX, *p, "字符串缺少起始引号");
        return NULL;
    }
    (*p)++;
    // 动态缓冲:原 4096 定长缓冲会在长字符串(>4KB)上静默截断→解析失败整包返空
    // (LSP didOpen 全文必超 4KB,实测抓获)。按倍增扩容,长度以 pos 为准(二进制安全)。
    size_t cap = 256, pos = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        fprintf(stderr, "[玄铁运行时错误] 解(): 内存不足(字符串解析缓冲分配失败)\n");
        exit(1);
    }
    while (**p && **p != '"') {
        if (pos + 8 >= cap) {
            char* nb = (char*)realloc(buf, cap * 2);
            if (!nb) {
                fprintf(stderr, "[玄铁运行时错误] 解(): 内存不足(字符串解析缓冲扩容失败)\n");
                free(buf);
                exit(1);
            }
            buf = nb;
            cap *= 2;
        }
        if (**p == '\\') {
            (*p)++;
            switch (**p) {
                case '"':  buf[pos++] = '"';  break;
                case '\\': buf[pos++] = '\\'; break;
                case '/':  buf[pos++] = '/';  break;
                case 'n':  buf[pos++] = '\n'; break;
                case 't':  buf[pos++] = '\t'; break;
                case 'r':  buf[pos++] = '\r'; break;
                case 'f':  buf[pos++] = '\f'; break;
                case 'b':  buf[pos++] = '\b'; break;
                case 'u': {
                    // 严格:必须恰好 4 个十六进制位(旧实现遇到不足 4 位时静默吞字符)
                    unsigned codepoint = 0;
                    for (int h = 0; h < 4; h++) {
                        (*p)++;
                        int d = json_hex_digit(**p);
                        if (d < 0) {
                            free(buf);
                            json_set_failure(JSON_PARSE_SYNTAX, *p, "\\u 转义需要恰好 4 位十六进制数字");
                            return NULL;
                        }
                        codepoint = (codepoint << 4) | (unsigned)d;
                    }
                    // 编码口径与旧实现一致(U+10000 以上的代理对按单码点 3 字节,已知限制)
                    if (codepoint < 0x80) { buf[pos++] = (char)codepoint; }
                    else if (codepoint < 0x800) { buf[pos++] = (char)(0xC0 | (codepoint >> 6)); buf[pos++] = (char)(0x80 | (codepoint & 0x3F)); }
                    else { buf[pos++] = (char)(0xE0 | (codepoint >> 12)); buf[pos++] = (char)(0x80 | ((codepoint >> 6) & 0x3F)); buf[pos++] = (char)(0x80 | (codepoint & 0x3F)); }
                    break;
                }
                default: {
                    // JSON 只允许 " \ / b f n r t u 八种转义;未知转义是非法 JSON
                    free(buf);
                    json_set_failure(JSON_PARSE_SYNTAX, *p, "字符串含非法转义序列");
                    return NULL;
                }
            }
        } else {
            buf[pos++] = **p;
        }
        (*p)++;
    }
    if (**p != '"') {
        free(buf);
        json_set_failure(JSON_PARSE_SYNTAX, *p, "字符串缺少结束引号");
        return NULL;
    }
    (*p)++;
    XTString* res = xt_string_new_len(buf, pos);
    free(buf);
    return res;
}

// 严格解析 JSON 整数 token(可选负号 + 十进制数字):返回 1=成功,0=超出 int64 或语法非法。
// 前导零按数值处理("000123"=123);有效位 >19 直接判越界;最终域检查在调用方做。
static int _xt_json_parse_int64(const char* start, size_t len, int64_t* out) {
    size_t i = 0;
    int neg = 0;
    if (i < len && start[i] == '-') { neg = 1; i++; }
    while (i < len && start[i] == '0') i++;   // 跳过前导零
    if (i == len) { *out = 0; return 1; }     // "0"/"-0"/"000" 等
    size_t sig = len - i;
    if (sig > 19) return 0;                   // int64 十进制有效位最多 19 位
    char buf[24];
    size_t n = 0;
    if (neg) buf[n++] = '-';
    memcpy(buf + n, start + i, sig);
    n += sig;
    buf[n] = '\0';
    errno = 0;
    char* end = NULL;
    long long v = strtoll(buf, &end, 10);
    if (errno == ERANGE || end == buf || *end != '\0') return 0;
    *out = (int64_t)v;
    return 1;
}

static XTValue json_parse_number(const char** p) {
    const char* start = *p;
    int is_int = 1;   // 纯整数 token(无小数/指数)才走 整 的标记编码域检查
    if (**p == '-') (*p)++;
    const char* int_part = *p;
    while (**p >= '0' && **p <= '9') (*p)++;
    if (*p == int_part) {
        // JSON 数字:可选负号后必须有至少一位整数数字("-.5"/"-" 都不是合法 JSON)
        json_set_failure(JSON_PARSE_SYNTAX, start, "数字缺少整数部分");
        *p = start;
        return XT_NULL;
    }
    if (**p == '.') {
        is_int = 0;
        (*p)++;
        const char* frac = *p;
        while (**p >= '0' && **p <= '9') (*p)++;
        if (*p == frac) {
            json_set_failure(JSON_PARSE_SYNTAX, start, "小数点后缺少数字");
            *p = start;
            return XT_NULL;
        }
    }
    if (**p == 'e' || **p == 'E') {
        is_int = 0;
        (*p)++;
        if (**p == '+' || **p == '-') (*p)++;
        const char* exp_part = *p;
        while (**p >= '0' && **p <= '9') (*p)++;
        if (*p == exp_part) {
            json_set_failure(JSON_PARSE_SYNTAX, start, "指数部分缺少数字");
            *p = start;
            return XT_NULL;
        }
    }
    size_t len = (size_t)(*p - start);
    if (is_int) {
        int64_t iv = 0;
        // issue #150/#153:整 的标记编码域 ±(2^62-1)。越界必须显式诊断并让整份解析失败,
        // 绝不静默 XT_FROM_INT 溢出(旧行为:2^62 读成 -2^62,无任何提示)。
        if (!_xt_json_parse_int64(start, len, &iv) || !XT_INT_IN_TAG_RANGE(iv)) {
            int show = (int)(len > 64 ? 64 : len);
            char detail[96];
            snprintf(detail, sizeof(detail), "整数值超出 整 可表示域 ±(2^62-1): %.*s", show, start);
            json_range_failure(start, detail);
            return XT_NULL;
        }
        return XT_FROM_INT(iv);
    }
    // issue #145:浮点/指数 token 必须用 strtod 保真。旧实现 memcpy+atoll:
    // 0.1→0、1e3→1、3.14→3,与 JSON 数字语义完全脱节。纯整数 token 不会走到这里。
    if (len >= 128) {
        char detail[96];
        snprintf(detail, sizeof(detail), "数值字面量过长(超过 127 字节): %.*s", 48, start);
        json_range_failure(start, detail);
        return XT_NULL;
    }
    char num[128];
    memcpy(num, start, len); num[len] = '\0';
    errno = 0;
    char* end = NULL;
    double dv = strtod(num, &end);
    if (!end || *end != '\0') {
        json_set_failure(JSON_PARSE_SYNTAX, start, "数字字面量非法");
        return XT_NULL;
    }
    if (!isfinite(dv)) {
        // 十进制溢出(如 1e400)→ ±Inf:JSON 里没有 Inf 字面量,不能静默接受
        char detail[96];
        snprintf(detail, sizeof(detail), "浮点数值超出 double 可表示范围: %.*s",
                 (int)(len > 40 ? 40 : len), start);
        json_range_failure(start, detail);
        return XT_NULL;
    }
    // 下溢(如 1e-400 → 0.0/次正规)按 IEEE 舍入接受:十进制 JSON 无法逐位保真,
    // 与 Python/serde_json 等常见解析器口径一致;仅上溢/NaN 判失败。
    return (XTValue)xt_float_new(dv);
}

static XTValue json_parse_object(const char** p) {
    if (**p != '{') {
        json_set_failure(JSON_PARSE_SYNTAX, *p, "对象缺少起始 '{'");
        return XT_NULL;
    }
    (*p)++;
    XTValue dict = xt_dict_new(16);
    json_skip_ws(p);
    if (**p == '}') { (*p)++; return dict; }
    while (1) {
        json_skip_ws(p);
        if (**p != '"') {
            json_set_failure(JSON_PARSE_SYNTAX, *p, "对象键必须是字符串");
            xt_release(dict);
            return XT_NULL;
        }
        XTString* key = json_parse_string(p);
        if (!key) { xt_release(dict); return XT_NULL; }
        json_skip_ws(p);
        if (**p != ':') {
            json_set_failure(JSON_PARSE_SYNTAX, *p, "对象键后缺少 ':'");
            xt_release((XTValue)key); xt_release(dict);
            return XT_NULL;
        }
        (*p)++;
        json_skip_ws(p);
        XTValue val = json_parse_value(p);
        // issue #150/#153:越界整数等粘滞错误 → 整份解析失败(不把坏值当 null 塞进结果)
        if (g_json_parse_status != JSON_PARSE_OK) {
            xt_release((XTValue)key); xt_release(dict);
            return XT_NULL;
        }
        xt_dict_set(dict, (XTValue)key, val);
        xt_release((XTValue)key);
        if (val != XT_NULL && !XT_IS_INT(val)) xt_release(val);
        json_skip_ws(p);
        if (**p == '}') { (*p)++; return dict; }
        if (**p != ',') {
            json_set_failure(JSON_PARSE_SYNTAX, *p, "对象成员之间缺少 ','");
            xt_release(dict);
            return XT_NULL;
        }
        (*p)++;
    }
}

static XTValue json_parse_array(const char** p) {
    if (**p != '[') {
        json_set_failure(JSON_PARSE_SYNTAX, *p, "数组缺少起始 '['");
        return XT_NULL;
    }
    (*p)++;
    XTValue arr = xt_array_new(16);
    json_skip_ws(p);
    if (**p == ']') { (*p)++; return arr; }
    while (1) {
        json_skip_ws(p);
        XTValue val = json_parse_value(p);
        if (g_json_parse_status != JSON_PARSE_OK) { xt_release(arr); return XT_NULL; }   // issue #150/#153
        xt_array_append(arr, val);
        if (val != XT_NULL && !XT_IS_INT(val)) xt_release(val);
        json_skip_ws(p);
        if (**p == ']') { (*p)++; return arr; }
        if (**p != ',') {
            json_set_failure(JSON_PARSE_SYNTAX, *p, "数组元素之间缺少 ','");
            xt_release(arr);
            return XT_NULL;
        }
        (*p)++;
    }
}

static XTValue json_parse_value(const char** p) {
    json_skip_ws(p);
    const char* start = *p;
    if (**p == '"') {
        XTString* s = json_parse_string(p);
        return s ? (XTValue)s : XT_NULL;
    }
    if ((**p >= '0' && **p <= '9') || **p == '-') return json_parse_number(p);
    if (**p == '{') return json_parse_object(p);
    if (**p == '[') return json_parse_array(p);
    if (strncmp(*p, "true", 4) == 0) { *p += 4; return XT_TRUE; }
    if (strncmp(*p, "false", 5) == 0) { *p += 5; return XT_FALSE; }
    if (strncmp(*p, "null", 4) == 0) { *p += 4; return XT_NULL; }
    // 未知 token:不是合法 JSON 值。到达结尾时不在这里判错——由调用方按上下文区分
    // 「空输入」(顶层)与「容器被截断」(语法错误)。
    if (**p != '\0') json_set_failure(JSON_PARSE_SYNTAX, start, "此处不是合法的 JSON 值");
    return XT_NULL;
}

// 统一解析入口:返回 JSON_PARSE_* 状态;成功时 *out_val 持有新建值(引用计数 1)。
// quiet=1 时不向 stderr 打数值越界诊断(试解 把原因放进 .错误)。
static int xt_json_parse_impl(XTString* json_str, XTValue* out_val, int quiet) {
    *out_val = XT_NULL;
    g_json_parse_status = JSON_PARSE_OK;
    g_json_parse_err_pos = 0;
    g_json_parse_err_detail[0] = '\0';
    g_json_parse_quiet = quiet;
    if (!json_str || json_str->length == 0) {
        g_json_parse_status = JSON_PARSE_EMPTY;
        return JSON_PARSE_EMPTY;
    }
    const char* base = json_str->data;
    const char* p = base;
    // issue #151:入口跳过 UTF-8 BOM(EF BB BF)。解() 的入参是任意字符串,入口容错属入口自身
    // 责任(Windows 记事本/部分编辑器默认给 UTF-8 加 BOM);文件.读 的字节语义不变。
    if (json_str->length >= 3
        && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }
    g_json_parse_base = base;
    json_skip_ws(&p);
    if (*p == '\0') {
        // 空串 / 只有 BOM / 只有空白:归入「空输入」,不是「非法 JSON」
        g_json_parse_status = JSON_PARSE_EMPTY;
        return JSON_PARSE_EMPTY;
    }
    XTValue result = json_parse_value(&p);
    if (g_json_parse_status != JSON_PARSE_OK) {
        if (result != XT_NULL && !XT_IS_INT(result)) xt_release(result);
        return g_json_parse_status;
    }
    json_skip_ws(&p);
    if (*p != '\0') {
        // 旧实现静默忽略尾部垃圾("123abc" 解出 123);非法 JSON 必须整份失败
        json_set_failure(JSON_PARSE_SYNTAX, p, "JSON 文本末尾有多余内容");
        if (result != XT_NULL && !XT_IS_INT(result)) xt_release(result);
        return JSON_PARSE_SYNTAX;
    }
    *out_val = result;
    return JSON_PARSE_OK;
}

XTValue xt_json_deserialize(XTString* json_str) {
    if (!json_str) return XT_NULL;
    // 非字符串输入(标记整数/布尔/空/结果/字典等)显式报错退出——原行为直接读 type/length/data
    // 字段:对 结果 容器(如 文件.读 的返回值)解引用即段错误(0xC0000005),且 尝试/捕捉 无法兜住。
    // 与 xt_member_missing/xt_index_bad 同规:「宁可报错退出也不静默跳过」。
    if (!xt_is_real_ptr((XTValue)json_str) || ((XTObject*)json_str)->type_id != XT_TYPE_STRING) {
        fprintf(stderr, "运行时错误: 解(JSON反序列化) 收到非字符串输入\n");
        fprintf(stderr, "  提示: 解 只接受字符串;文件.读 等返回 结果 容器,请先 若 r.成功 { 解(r.值) } 再使用。\n");
        exit(1);
    }
    // 兼容契约(issue #146):空串 / 非法 JSON / JSON null 一律返回 空。这是写死的旧行为;
    // 需要区分三态请用 xt_json_try_deserialize(见 GUIDE/关键字/解.md)。
    XTValue result = XT_NULL;
    if (xt_json_parse_impl(json_str, &result, 0) != JSON_PARSE_OK) return XT_NULL;
    return result;
}

// issue #146:三态 JSON 反序列化(返回 结果)。
// 成功: .成功=真,.值=解析值(合法 null → .值=空,仍算成功);
// 失败: .成功=假,.错误=原因文本,前缀区分 "空输入" / "非法 JSON" / "数值越界"。
// 语言层 v1 内建:试解(文本);C ABI 符号仍为 xt_json_try_deserialize(i64)。
XTValue xt_json_try_deserialize(XTValue json_val) {
    if (!xt_is_real_ptr(json_val) || ((XTObject*)json_val)->type_id != XT_TYPE_STRING) {
        fprintf(stderr, "运行时错误: 试解(JSON三态反序列化) 收到非字符串输入\n");
        fprintf(stderr, "  提示: 试解 只接受字符串;文件.读 等返回 结果 容器,请先 若 r.成功 { 试解(r.值) } 再使用。\n");
        exit(1);
    }
    XTString* json_str = (XTString*)json_val;
    XTValue parsed = XT_NULL;
    int status = xt_json_parse_impl(json_str, &parsed, 1);
    if (status == JSON_PARSE_OK) {
        XTValue res = (XTValue)xt_result_new(1, (void*)parsed, NULL);
        if (parsed != XT_NULL && !XT_IS_INT(parsed)) xt_release(parsed);  // 结果容器已持有一次引用
        return res;
    }
    char msg[256];
    switch (status) {
        case JSON_PARSE_EMPTY:
            snprintf(msg, sizeof(msg), "空输入: JSON 文本为空或仅含 BOM/空白");
            break;
        case JSON_PARSE_RANGE:
            snprintf(msg, sizeof(msg), "数值越界: %s",
                     g_json_parse_err_detail[0] ? g_json_parse_err_detail : "JSON 数字超出可表示范围");
            break;
        default:
            if (g_json_parse_err_detail[0]) {
                snprintf(msg, sizeof(msg), "非法 JSON: %s(第 %llu 字节处)",
                         g_json_parse_err_detail, (unsigned long long)(g_json_parse_err_pos + 1));
            } else {
                snprintf(msg, sizeof(msg), "非法 JSON: 第 %llu 字节处语法不合法",
                         (unsigned long long)(g_json_parse_err_pos + 1));
            }
            break;
    }
    XTString* err = xt_string_new(msg);
    XTValue res = (XTValue)xt_result_new(0, NULL, (void*)err);
    xt_release((XTValue)err);   // 结果容器已持有一次引用
    return res;
}

// --- 通用算术与位运算 Fallback ---

/**
 * @brief 自拼接专用追加(s = s + X 的编译落点):字符串情形原地追加优先,其余回退 xt_rt_add。
 * 契约:不消耗 a/b 的引用;原地复用 a 时先 retain 预支(调用方随后 release a 一次,净平衡)。
 */
XTValue xt_string_append(XTValue a, XTValue b) {
    int aStr = xt_is_real_ptr(a) && ((XTObject*)a)->type_id == XT_TYPE_STRING;
    int bStr = xt_is_real_ptr(b) && ((XTObject*)b)->type_id == XT_TYPE_STRING;
    if (aStr || bStr) {
        XTString* sa; int saOwned = 0;
        if (aStr) { sa = (XTString*)a; } else { sa = xt_obj_to_string(a); saOwned = 1; }
        XTString* sb; int sbOwned = 0;
        if (bStr) { sb = (XTString*)b; } else { sb = xt_obj_to_string(b); sbOwned = 1; }
        XTString* r = xt_concat_raw(sa, sb->data, sb->length, 1);   // 自拼接路径:load 未 retain,阈值 1
        if (saOwned) xt_release((XTValue)sa);
        if (sbOwned) xt_release((XTValue)sb);
        return (XTValue)r;
    }
    return xt_rt_add(a, b);
}

/* issue #153:整的标记编码域为 ±(2^62-1)。加法/减法/乘法/位移/位运算都可能把结果
   推出域外(旧实现直接 XT_FROM_INT 左移,静默溢出成负值);这里统一做域检查。
   在 尝试 块内抛可捕捉异常,否则明确 stderr + exit(1)——与除零路径同纪律,绝不静默。 */
static void xt_int_overflow(const char* op) {
    if (xt_exc_active()) {
        /* xt_exc_raise 保存的是指针,必须传字符串常量,不能传栈缓冲 */
        xt_exc_raise("整数溢出(超出可表示域 ±2^62-1)");
        return;
    }
    fprintf(stderr,
            "[玄铁运行时错误] 整数运算溢出:%s 的结果超出 整 可表示域 ±(2^62-1)\n"
            "  整 采用 tagged 编码 (值<<1)|1,越域会静默失真;本实现选择显式报错。\n",
            op);
    exit(1);
}

static XTValue xt_int_checked(const char* op, int64_t v) {
    if (!XT_INT_IN_TAG_RANGE(v)) {
        xt_int_overflow(op);
        return XT_FROM_INT(0);   /* 尝试块路径:raise 后返回占位,语句轮询会转异常 */
    }
    return XT_FROM_INT(v);
}

/* 编译器静态整数内联路径的带检查原生运算(issue #153):
   入参/返回都是未标记 raw i64;溢出/越域时与装箱路径同一套 fail-loud 语义。 */
static int64_t xt_int_raw_checked(const char* op, int64_t v) {
    if (!XT_INT_IN_TAG_RANGE(v)) {
        xt_int_overflow(op);
        return 0;
    }
    return v;
}

int64_t xt_int_add_raw(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_add_overflow(a, b, &r)) { xt_int_overflow("加"); return 0; }
    return xt_int_raw_checked("加", r);
}

int64_t xt_int_sub_raw(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_sub_overflow(a, b, &r)) { xt_int_overflow("减"); return 0; }
    return xt_int_raw_checked("减", r);
}

int64_t xt_int_mul_raw(int64_t a, int64_t b) {
    int64_t r;
    if (__builtin_mul_overflow(a, b, &r)) { xt_int_overflow("乘"); return 0; }
    return xt_int_raw_checked("乘", r);
}

int64_t xt_int_div_raw(int64_t a, int64_t b) {
    if (b == 0) return 0;   /* 编译器快路径零除数已分流到 xt_rt_div;这里兜底返 0 */
    if (a == INT64_MIN && b == -1) { xt_int_overflow("除"); return 0; }
    return xt_int_raw_checked("除", a / b);
}

int64_t xt_int_mod_raw(int64_t a, int64_t b) {
    if (b == 0) return 0;
    if (a == INT64_MIN && b == -1) return 0;   /* 余数恒 0 */
    return xt_int_raw_checked("模", a % b);
}

int64_t xt_int_and_raw(int64_t a, int64_t b) { return xt_int_raw_checked("位与", a & b); }
int64_t xt_int_or_raw(int64_t a, int64_t b)  { return xt_int_raw_checked("位或", a | b); }
int64_t xt_int_xor_raw(int64_t a, int64_t b) { return xt_int_raw_checked("位异或", a ^ b); }

int64_t xt_int_not_raw(int64_t a) { return xt_int_raw_checked("取反", ~a); }

int64_t xt_int_shl_raw(int64_t a, int64_t sh) {
    if (sh < 0 || sh >= 63) { xt_int_overflow("左移"); return 0; }
    return xt_int_raw_checked("左移", (int64_t)((uint64_t)a << (unsigned)sh));
}

int64_t xt_int_shr_raw(int64_t a, int64_t sh) {
    if (sh < 0 || sh >= 63) { xt_int_overflow("右移"); return 0; }
    return xt_int_raw_checked("右移", a >> (unsigned)sh);
}

XTValue xt_rt_add(XTValue a, XTValue b) {
    // 字符串拼接分派:任一侧为字符串对象 → 字符串化拼接(与 & 运算符、GSC 解释器语义一致)。
    // 编译器对静态不可证纯整数的 boxed i64 一律落到这里——boxed 可能是字符串指针,
    // 绝不可按整数内联 add(指针算术产出野指针,release 即堆损坏)。
    int aStr = xt_is_real_ptr(a) && ((XTObject*)a)->type_id == XT_TYPE_STRING;
    int bStr = xt_is_real_ptr(b) && ((XTObject*)b)->type_id == XT_TYPE_STRING;
    if (aStr || bStr) {
        // 字符串侧直接引用(不经 obj_to_string 的 retain)——否则左串 ref 恒 ≥2,
        // concat 的独占原地追加快路径永不命中(拼接退化为 O(n²))。
        XTString* sa; int saOwned = 0;
        if (aStr) { sa = (XTString*)a; } else { sa = xt_obj_to_string(a); saOwned = 1; }
        XTString* sb; int sbOwned = 0;
        if (bStr) { sb = (XTString*)b; } else { sb = xt_obj_to_string(b); sbOwned = 1; }
        XTString* r = xt_string_concat(sa, sb);
        if (saOwned) xt_release((XTValue)sa);
        if (sbOwned) xt_release((XTValue)sb);
        return (XTValue)r;
    }
    if (XT_IS_INT(a) && XT_IS_INT(b)) {
        int64_t r;
        if (__builtin_add_overflow(XT_TO_INT(a), XT_TO_INT(b), &r)) { xt_int_overflow("加"); return XT_FROM_INT(0); }
        return xt_int_checked("加", r);
    }
    // 浮点分派:任一侧浮点对象且两侧均可数值化(整/浮混合提升)→ double 运算,结果装箱浮点
    {
        double _da, _db;
        int _af = XT_IS_REAL_PTR(a) && ((XTObject*)a)->type_id == XT_TYPE_FLOAT;
        int _bf = XT_IS_REAL_PTR(b) && ((XTObject*)b)->type_id == XT_TYPE_FLOAT;
        if ((_af || _bf) && _xt_as_double(a, &_da) && _xt_as_double(b, &_db)) {
            return (XTValue)xt_float_new(_da + _db);
        }
    }
    {
        int64_t r;
        if (__builtin_add_overflow(xt_to_int(a), xt_to_int(b), &r)) { xt_int_overflow("加"); return XT_FROM_INT(0); }
        return xt_int_checked("加", r);
    }
}

XTValue xt_rt_sub(XTValue a, XTValue b) {
    if (XT_IS_INT(a) && XT_IS_INT(b)) {
        int64_t r;
        if (__builtin_sub_overflow(XT_TO_INT(a), XT_TO_INT(b), &r)) { xt_int_overflow("减"); return XT_FROM_INT(0); }
        return xt_int_checked("减", r);
    }
    {
        double _da, _db;
        int _af = XT_IS_REAL_PTR(a) && ((XTObject*)a)->type_id == XT_TYPE_FLOAT;
        int _bf = XT_IS_REAL_PTR(b) && ((XTObject*)b)->type_id == XT_TYPE_FLOAT;
        if ((_af || _bf) && _xt_as_double(a, &_da) && _xt_as_double(b, &_db)) {
            return (XTValue)xt_float_new(_da - _db);
        }
    }
    {
        int64_t r;
        if (__builtin_sub_overflow(xt_to_int(a), xt_to_int(b), &r)) { xt_int_overflow("减"); return XT_FROM_INT(0); }
        return xt_int_checked("减", r);
    }
}

XTValue xt_rt_mul(XTValue a, XTValue b) {
    if (XT_IS_INT(a) && XT_IS_INT(b)) {
        int64_t r;
        if (__builtin_mul_overflow(XT_TO_INT(a), XT_TO_INT(b), &r)) { xt_int_overflow("乘"); return XT_FROM_INT(0); }
        return xt_int_checked("乘", r);
    }
    {
        double _da, _db;
        int _af = XT_IS_REAL_PTR(a) && ((XTObject*)a)->type_id == XT_TYPE_FLOAT;
        int _bf = XT_IS_REAL_PTR(b) && ((XTObject*)b)->type_id == XT_TYPE_FLOAT;
        if ((_af || _bf) && _xt_as_double(a, &_da) && _xt_as_double(b, &_db)) {
            return (XTValue)xt_float_new(_da * _db);
        }
    }
    {
        int64_t r;
        if (__builtin_mul_overflow(xt_to_int(a), xt_to_int(b), &r)) { xt_int_overflow("乘"); return XT_FROM_INT(0); }
        return xt_int_checked("乘", r);
    }
}

XTValue xt_rt_div(XTValue a, XTValue b) {
    // 浮点分派(除零与整数路径同约定:无尝试块时返 0.0;有活动尝试块则抛可捕捉异常)
    {
        double _da, _db;
        int _af = XT_IS_REAL_PTR(a) && ((XTObject*)a)->type_id == XT_TYPE_FLOAT;
        int _bf = XT_IS_REAL_PTR(b) && ((XTObject*)b)->type_id == XT_TYPE_FLOAT;
        if ((_af || _bf) && _xt_as_double(a, &_da) && _xt_as_double(b, &_db)) {
            if (_db == 0.0) {
                if (xt_exc_active()) { xt_exc_raise("除数不能为零"); }
                return (XTValue)xt_float_new(0.0);
            }
            return (XTValue)xt_float_new(_da / _db);
        }
    }
     int64_t vb = xt_to_int(b);
     if (vb == 0) {
         if (xt_exc_active()) { xt_exc_raise("除数不能为零"); }
         return XT_FROM_INT(0);
     }
     {
         int64_t va = xt_to_int(a);
         if (va == INT64_MIN && vb == -1) { xt_int_overflow("除"); return XT_FROM_INT(0); }
         return xt_int_checked("除", va / vb);
     }
 }

 XTValue xt_rt_mod(XTValue a, XTValue b) {
    {
        double _da, _db;
        int _af = XT_IS_REAL_PTR(a) && ((XTObject*)a)->type_id == XT_TYPE_FLOAT;
        int _bf = XT_IS_REAL_PTR(b) && ((XTObject*)b)->type_id == XT_TYPE_FLOAT;
        if ((_af || _bf) && _xt_as_double(a, &_da) && _xt_as_double(b, &_db)) {
            if (_db == 0.0) {
                if (xt_exc_active()) { xt_exc_raise("除数不能为零"); }
                return (XTValue)xt_float_new(0.0);
            }
            return (XTValue)xt_float_new(fmod(_da, _db));
        }
    }
    int64_t vb = xt_to_int(b);
    if (vb == 0) {
        if (xt_exc_active()) { xt_exc_raise("除数不能为零"); }
        return XT_FROM_INT(0);
    }
    {
        int64_t va = xt_to_int(a);
        if (va == INT64_MIN && vb == -1) return XT_FROM_INT(0);   /* 余数恒 0,不越域 */
        return xt_int_checked("模", va % vb);
    }
}

XTValue xt_bit_and(XTValue a, XTValue b) {
    return xt_int_checked("位与", xt_to_int(a) & xt_to_int(b));
}

XTValue xt_bit_or(XTValue a, XTValue b) {
    return xt_int_checked("位或", xt_to_int(a) | xt_to_int(b));
}

XTValue xt_bit_xor(XTValue a, XTValue b) {
    return xt_int_checked("位异或", xt_to_int(a) ^ xt_to_int(b));
}

XTValue xt_bit_shl(XTValue a, XTValue b) {
    int64_t sh = xt_to_int(b);
    if (sh < 0 || sh >= 63) { xt_int_overflow("左移"); return XT_FROM_INT(0); }
    {
        uint64_t raw = (uint64_t)xt_to_int(a) << (unsigned)sh;
        return xt_int_checked("左移", (int64_t)raw);
    }
}

XTValue xt_bit_shr(XTValue a, XTValue b) {
    int64_t sh = xt_to_int(b);
    if (sh < 0 || sh >= 63) { xt_int_overflow("右移"); return XT_FROM_INT(0); }
    return xt_int_checked("右移", xt_to_int(a) >> (unsigned)sh);
}

/**
 * @brief 以「继承本进程控制台」的方式运行可执行文件并等待结束(供编译器 `跑`/`pao` 指令用)。
 *
 * 与 执 的区别:执 走管道捕获 + CREATE_NO_WINDOW,交互式程序(输/REPL/TUI)会被废掉;
 * 本函数不建管道、不加隐藏标志,子进程的 stdin/stdout/stderr 与父进程同一份,退出码原样返回。
 * 语义对齐 `go run` / `cargo run`:编译产物落在缓存目录、跑完即清理、参数与退出码透传。
 *
 * @param exe_val 可执行文件路径(UTF-8 字符串)
 * @param args_val 传给程序的参数数组(不含程序名;可为空数组)
 * @return 子进程退出码(启动失败返回 -1)
 */
#ifdef _WIN32
static void _xt_append_quoted(wchar_t* out, size_t cap, size_t* pos, const wchar_t* s) {
    // MSVCRT 引号规则:含空白/引号则整体加引号;引号前与结尾的连续反斜杠需翻倍
    size_t n = wcslen(s);
    int need = 0;
    for (size_t i = 0; i < n; i++) { if (s[i] == L' ' || s[i] == L'\t' || s[i] == L'"') { need = 1; break; } }
    if (!need) {
        if (*pos + n + 1 < cap) { wcsncpy(out + *pos, s, n); *pos += n; out[*pos] = 0; }
        return;
    }
    if (*pos + 1 < cap) { out[(*pos)++] = L'"'; out[*pos] = 0; }
    size_t bs = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == L'\\') { bs++; continue; }
        if (s[i] == L'"') {
            for (size_t k = 0; k < bs * 2 + 1; k++) { if (*pos + 2 < cap) { out[(*pos)++] = L'\\'; out[*pos] = 0; } }
            bs = 0;
            if (*pos + 2 < cap) { out[(*pos)++] = L'"'; out[*pos] = 0; }
            continue;
        }
        for (size_t k = 0; k < bs; k++) { if (*pos + 2 < cap) { out[(*pos)++] = L'\\'; out[*pos] = 0; } }
        bs = 0;
        if (*pos + 2 < cap) { out[(*pos)++] = s[i]; out[*pos] = 0; }
    }
    for (size_t k = 0; k < bs * 2; k++) { if (*pos + 2 < cap) { out[(*pos)++] = L'\\'; out[*pos] = 0; } }
    if (*pos + 1 < cap) { out[(*pos)++] = L'"'; out[*pos] = 0; }
}

static int _xt_run_inherit_code(XTValue exe_val, XTValue args_val) {
    if (!XT_IS_REAL_PTR(exe_val)) return -1;
    XTString* exe = (XTString*)exe_val;
    if (!exe->data || exe->length == 0) return -1;

    // 拼命令行:先放程序名(必要时加引号),再逐个追加参数
    size_t cap = 4096;
    wchar_t* cmdline = (wchar_t*)malloc(cap * sizeof(wchar_t));
    if (!cmdline) return -1;
    cmdline[0] = 0;
    size_t pos = 0;
    int wn = MultiByteToWideChar(CP_UTF8, 0, exe->data, -1, NULL, 0);
    wchar_t* wexe = (wchar_t*)malloc((size_t)wn * sizeof(wchar_t));
    if (!wexe) { free(cmdline); return -1; }
    MultiByteToWideChar(CP_UTF8, 0, exe->data, -1, wexe, wn);
    _xt_append_quoted(cmdline, cap, &pos, wexe);
    free(wexe);

    if (args_val != XT_NULL && XT_IS_REAL_PTR(args_val) && ((XTObject*)args_val)->type_id == XT_TYPE_ARRAY) {
        XTArray* arr = (XTArray*)args_val;
        if (arr->elem_kind == XT_ARRAY_KIND_F64) {
            free(cmdline);
            return -1;
        }
        for (size_t i = 0; i < arr->length; i++) {
            XTValue a = (XTValue)arr->elements[i];
            if (!XT_IS_REAL_PTR(a)) continue;
            XTString* as = (XTString*)a;
            int n2 = MultiByteToWideChar(CP_UTF8, 0, as->data, -1, NULL, 0);
            wchar_t* w = (wchar_t*)malloc((size_t)n2 * sizeof(wchar_t));
            if (!w) continue;
            MultiByteToWideChar(CP_UTF8, 0, as->data, -1, w, n2);
            if (pos + 1 < cap) { cmdline[pos++] = L' '; cmdline[pos] = 0; }
            _xt_append_quoted(cmdline, cap, &pos, w);
            free(w);
        }
    }

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    // bInheritHandles=TRUE 且不给 STARTF_USESTDHANDLES:子进程直接继承本进程的控制台句柄;
    // 不加 CREATE_NO_WINDOW —— 交互式程序要能正常读写终端
    BOOL created = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    free(cmdline);
    if (!created) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}
#else
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
static int _xt_run_inherit_code(XTValue exe_val, XTValue args_val) {
    if (!XT_IS_REAL_PTR(exe_val)) return -1;
    XTString* exe = (XTString*)exe_val;
    if (!exe->data || exe->length == 0) return -1;

    size_t argc = 1;
    if (args_val != XT_NULL && XT_IS_REAL_PTR(args_val) && ((XTObject*)args_val)->type_id == XT_TYPE_ARRAY) {
        argc += ((XTArray*)args_val)->length;
    }
    char** argv = (char**)calloc(argc + 1, sizeof(char*));
    if (!argv) return -1;
    argv[0] = exe->data;
    size_t k = 1;
    if (argc > 1) {
        XTArray* arr = (XTArray*)args_val;
        if (arr->elem_kind == XT_ARRAY_KIND_F64) {
            free(argv);
            return -1;
        }
        for (size_t i = 0; i < arr->length; i++) {
            XTValue a = (XTValue)arr->elements[i];
            if (!XT_IS_REAL_PTR(a)) continue;
            argv[k++] = ((XTString*)a)->data;
        }
    }
    argv[k] = NULL;
    // posix_spawn:多线程进程里比 fork 安全(编译器自身可能已起线程)
    pid_t pid = 0;
    int rc = posix_spawn(&pid, exe->data, NULL, NULL, argv, environ);
    free(argv);
    if (rc != 0) return -1;
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return (int)WEXITSTATUS(status);
    return -1;
}
#endif

/**
 * @brief 运行程序 → 清理临时产物 → **以子进程退出码结束本进程**(编译器 `跑`/`pao` 用)。
 *
 * 为什么不把退出码带回 XuanTie 层再 `终`:解析层目前只接受数字字面量(`终 3` 可以、
 * `终 码` 会被静默忽略退成 0——见 语法分析.xt 的 解析终止语句),故整条"运行+收场"
 * 放在运行时内一次做完,语义与 go run 一致:退出码透传、临时产物清理、不打印额外噪声。
 *
 * @param cleanup_val 需要清理的路径(空串 = 不清理;-sc 指定的用户产物传空串)
 */
void xt_run_inherit_exit(XTValue exe_val, XTValue args_val, XTValue cleanup_val) {
    int code = _xt_run_inherit_code(exe_val, args_val);
    if (cleanup_val != XT_NULL && XT_IS_REAL_PTR(cleanup_val)) {
        XTString* p = (XTString*)cleanup_val;
        if (p->data && p->length > 0) { (void)xt_file_delete(cleanup_val); }   // 内部自带重试
    }
    if (code < 0) {
        if (XT_IS_REAL_PTR(exe_val)) {
            fprintf(stderr, "错误: 无法运行编译产物: %s\n", ((XTString*)exe_val)->data);
        }
        fflush(NULL);
        exit(1);
    }
    fflush(NULL);
    exit(code);
}


/* ============================================================
 * C ABI 边界辅助(issue #164,实验)
 * 只服务编译器生成的 ASCII wrapper;不属于玄铁语言内建 API。
 * ============================================================ */
int64_t xt_cabi_string_new(const char* s) {
    XTString* str = xt_string_new(s ? s : "");
    return (int64_t)(uintptr_t)str;
}

char* xt_cabi_string_copy(int64_t val) {
    if (!xt_is_real_ptr((XTValue)val)) return NULL;
    XTObject* o = (XTObject*)(uintptr_t)val;
    if (o->type_id != XT_TYPE_STRING) {
        /* 非字符串返回值:明确返回 NULL;调用方头文件说明字符串返回值才用 */
        return NULL;
    }
    XTString* s = (XTString*)o;
    size_t n = (size_t)s->length;
    char* p = (char*)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s->data, n);
    p[n] = '\0';
    xt_release((XTValue)val);
    return p;
}

void xt_cabi_string_free(char* p) {
    free(p);
}
