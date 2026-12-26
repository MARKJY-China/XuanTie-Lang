#ifndef XT_RUNTIME_H
#define XT_RUNTIME_H

#ifdef _WIN32
#define _WIN32_WINNT 0x0600
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#ifdef _WIN32
#include <windows.h>
#endif

// 线程过程调用约定:Windows(_beginthreadex)要求 __stdcall;POSIX 平台留空
#if defined(_WIN32)
#define XT_THREAD_PROC __stdcall
#else
#define XT_THREAD_PROC
#endif
// 线程过程返回类型:Windows(_beginthreadex)用 unsigned;POSIX(pthread_create)用 void*
#if defined(_WIN32)
#define XT_THREAD_RET unsigned
#else
#define XT_THREAD_RET void*
#endif

/**
 * @file xt_runtime.h
 * @brief 玄铁编程语言 (XuanTie) 运行时环境头文件
 * 
 * 本文件定义了玄铁语言在 C 语言层面的运行时基础结构、值表示方法以及核心 API。
 * 运行时采用标记指针 (Tagged Pointer) 技术来高效表示不同类型的值。
 */

/**
 * @brief 玄铁基础对象头
 * 
 * 所有堆分配的对象 (如字符串、数组、字典等) 必须以该结构体作为起始成员。
 * 包含引用计数用于内存管理，以及类型 ID 用于运行时类型识别。
 */
typedef struct {
    uint32_t magic;             ///< 魔数，用于检测堆损坏 (0x58544F42 'XTOB')
    _Atomic uint32_t ref_count; ///< 引用计数 (原子操作)
    uint32_t type_id;           ///< 类型标识符 (XT_TYPE_*)
} XTObject;

#define XT_MAGIC 0x58544F42

/**
 * @brief 统一值类型 (标记指针)
 * 
 * XTValue 是玄铁语言中所有变量的底层表示类型。
 * 
 * 标记规则:
 * - 最低位 (LSB) 为 1: 表示 63 位带符号整数。
 * - 最低位 (LSB) 为 0: 表示真实内存指针或特殊的常量 (如空值、布尔值)。
 */
typedef uintptr_t XTValue;

// 标记位与掩码定义
#define XT_TAG_INT      0x1ULL
#define XT_TAG_MASK     0x1ULL

// 宏定义：类型识别与转换
#define XT_IS_INT(v)    (((v) & XT_TAG_MASK) == XT_TAG_INT)
#define XT_IS_PTR(v)    (!XT_IS_INT(v))

// 真实堆指针检测——排除 XT_FALSE(0x2)、XT_TRUE(0x4)、XT_NULL(0x0) 等小常量
// 这些小值 LSB=0 被 XT_IS_PTR 误判为指针，解引用会造成段错误
// 现代 OS 上合法堆地址始终 > 4096 (0x1000)
#define XT_IS_REAL_PTR(v)  (!XT_IS_INT(v) && (v) > 4096)

/// 将 C 整数转换为标记后的 XTValue
#define XT_FROM_INT(i)  (((XTValue)(i) << 1) | XT_TAG_INT)
/// 从标记后的 XTValue 提取原始整数
#define XT_TO_INT(v)    ((int64_t)((intptr_t)(v) >> 1))

// 整 的标记编码可表示域(issue #150/#153):值左移 1 位装箱,契约域为对称的 ±(2^62-1)
// (-2^62 虽在二进制上可编码,但按对称口径同样视为越界,便于编译期/运行时同一判据)。
// 超出该域的值不得再经 XT_FROM_INT 装箱(左移会静默溢进符号位);运行时入口
// (解() 数字解析、整()/化() 数值转换等)必须在装箱前显式报错,而不是静默失真。
#define XT_INT_TAG_MAX   ((int64_t)4611686018427387903LL)    ///<  2^62-1
#define XT_INT_TAG_MIN   (-(int64_t)4611686018427387903LL)   ///< -(2^62-1)
#define XT_INT_IN_TAG_RANGE(v) ((int64_t)(v) >= XT_INT_TAG_MIN && (int64_t)(v) <= XT_INT_TAG_MAX)

/**
 * @brief 特殊常量定义 (均为偶数地址，LSB=0)
 * 
 * 通过高位特定位模式与普通指针区分 (目前简单使用固定小数值)。
 */
#define XT_NULL         ((XTValue)0x0ULL) ///< 空值 (null)
#define XT_FALSE        ((XTValue)0x2ULL) ///< 布尔假 (false)
#define XT_TRUE         ((XTValue)0x4ULL) ///< 布尔真 (true)

#define XT_IS_BOOL(v)   ((v) == XT_TRUE || (v) == XT_FALSE)
#define XT_TO_BOOL(v)   ((v) == XT_TRUE)
#define XT_FROM_BOOL(b) ((b) ? XT_TRUE : XT_FALSE)

/**
 * @brief 类型 ID 常量
 */
#define XT_TYPE_INT       1 ///< 整数 (装箱形式，通常使用标记指针代替)
#define XT_TYPE_FLOAT     2 ///< 浮点数
#define XT_TYPE_STRING    3 ///< 字符串
#define XT_TYPE_BOOL      4 ///< 布尔值
#define XT_TYPE_ARRAY     5 ///< 数组 (列表)
#define XT_TYPE_DICT      6 ///< 字典 (映射)
#define XT_TYPE_INSTANCE  7 ///< 类实例
#define XT_TYPE_RESULT    8 ///< 结果容器 (Result)
#define XT_TYPE_FUNCTION  9 ///< 函数对象
#define XT_TYPE_BYTES     10 ///< 字节流 (Bytes)
#define XT_TYPE_TASK      11 ///< 异步任务 (Task)
#define XT_TYPE_CHANNEL   12 ///< 并发通道 (Channel)
#define XT_TYPE_ARENA     13 ///< 区域分配器 (Arena)
#define XT_TYPE_SOCKET    14 ///< 网络 socket
#define XT_TYPE_FILE      15 ///< 流式文件句柄
#define XT_TYPE_HANDLE    16 ///< 通用外部句柄(原生包用;带析构钩子)
#define XT_TYPE_PROCESS   17 ///< 子进程句柄(标准输入可写;关闭并等待释放)
#define XT_TYPE_BYTES_VIEW 18 ///< 字节视图(零拷贝窗口，持有源字节集引用)

// 内存管理常量
#define XT_REF_COUNT_IMMORTAL 0x7FFFFFFF ///< Arena 对象的引用计数，防止被释放

// --- 弱引用支持 ---
typedef struct XTWeakSlot {
    void* obj;                  ///< 被弱引用的对象 (XTObject*)
    XTValue* slot_addr;         ///< alloca 槽位（局部变量方式，可为 NULL）
    XTValue dict_val;           ///< 字典/实例值（字典方式，可为 XT_NULL）
    XTValue dict_key;           ///< 字典键（字典方式）
    struct XTWeakSlot* next;    ///< 链表指针
} XTWeakSlot;

/// 注册弱引用槽位：当 obj 被释放时 *slot_addr 将被置为 XT_NULL(0)
void xt_weak_init(XTValue* slot_addr, XTValue obj_val);
/// 字典弱引用赋值：不 retain 值，不 release 旧值（弱引用语义）
void xt_dict_set_weak(XTValue dict_val, XTValue key, XTValue value);
/// 注册字典弱引用槽位：当 obj 被释放时 dict[key] 将被置为 XT_NULL
void xt_dict_weak_init(XTValue dict_val, XTValue key, XTValue obj_val);

// --- 信号处理函(名字带点的顶层函数)与属性赋值约定 ---
/// 把函数对象 fn 以名字 name_val(字符串) 登记到全局信号表(接管 fn 的引用;同名再登记则替换旧项)。
/// 编译器在 main 入口为每个带点顶层函数调用一次。整数形参按 外 函 的通例都是装箱值。
void xt_signal_register(XTValue name_val, XTValue fn);
/// 按名字取信号处理函:返回函数对象的持有引用(调用方按语言 ARC 约定负责释放);未登记返回 空。
XTValue xt_signal_lookup(XTValue name_val);
/// 属性赋值约定:obj 含名为「置<key>」的方法(函数对象)时调用 该方法(obj, value) 并返回 1,
/// 否则返回 0(调用方按普通字段赋值)。三个实参均只借用,引用计数不变。
int64_t xt_prop_set(XTValue obj, XTValue key, XTValue value);

/**
 * @brief 函数对象结构
 */
typedef struct {
    XTObject header;
    void* func_ptr; ///< 底层 C 函数指针
    void* env;      ///< 闭包捕获环境
} XTFunction;

/**
 * @brief 字节流结构
 */
typedef struct {
    XTObject header;
    uint8_t* data;
    size_t length;
    size_t capacity;
    uint64_t revision; ///< 长度/容量变更版本；字节视图据此拒绝失效访问
} XTBytes;

/**
 * @brief 字节视图：源字节集的只读/可写窗口，不复制数据
 */
typedef struct {
    XTObject header;
    XTBytes* source;  ///< 持有引用，视图存活期间源不会释放
    size_t start;
    size_t length;
    uint64_t revision; ///< 创建时的源版本；源扩容/清空后失配
} XTBytesView;

/**
 * @brief 异步任务结构
 */
typedef struct {
    XTObject header;
    XTValue result;
    int status;   // 0: 运行中, 1: 已完成, 2: 失败
    int pool_id;  // 线程池任务 ID，-1 表示未提交
} XTTask;

// 异步任务 API (v0.2: 对接线程池)
#include "xt_scheduler.h"

XTTask* xt_async_spawn(void* func_ptr, XTValue arg);
XTValue xt_async_wait(XTValue task);
void    xt_async_notify_complete(XTTask* task);

/**
 * @brief 通道结构 (环形队列，v0.3: 条件变量支持阻塞)
 */
#if defined(_WIN32)
#include <windows.h>
typedef CRITICAL_SECTION xt_chan_mutex_t;
typedef CONDITION_VARIABLE xt_chan_cond_t;
#define XT_CHAN_MUTEX_INIT(m)   InitializeCriticalSection(m)
#define XT_CHAN_MUTEX_DESTROY(m) DeleteCriticalSection(m)
#define XT_CHAN_MUTEX_LOCK(m)    EnterCriticalSection(m)
#define XT_CHAN_MUTEX_UNLOCK(m)  LeaveCriticalSection(m)
#define XT_CHAN_COND_INIT(c)     InitializeConditionVariable(c)
#define XT_CHAN_COND_DESTROY(c)  /* no-op */
#define XT_CHAN_COND_WAIT(c,m,ms) SleepConditionVariableCS(c,m,ms)
#define XT_CHAN_COND_SIGNAL(c)   WakeConditionVariable(c)
#define XT_CHAN_COND_BROADCAST(c) WakeAllConditionVariable(c)
#else
#include <pthread.h>
typedef pthread_mutex_t xt_chan_mutex_t;
typedef pthread_cond_t  xt_chan_cond_t;
#define XT_CHAN_MUTEX_INIT(m)   pthread_mutex_init(m, NULL)
#define XT_CHAN_MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#define XT_CHAN_MUTEX_LOCK(m)    pthread_mutex_lock(m)
#define XT_CHAN_MUTEX_UNLOCK(m)  pthread_mutex_unlock(m)
#define XT_CHAN_COND_INIT(c)     pthread_cond_init(c, NULL)
#define XT_CHAN_COND_DESTROY(c)  pthread_cond_destroy(c)
#define XT_CHAN_COND_WAIT(c,m,ms) ({ \
    int _r; \
    /* ms<0 = 无限等待(对齐 Windows INFINITE):pthread_cond_wait 无超时参数 */ \
    if ((ms) < 0) { _r = (pthread_cond_wait(c, m) == 0); } \
    else { struct timespec _ts; clock_gettime(CLOCK_REALTIME, &_ts); \
        _ts.tv_sec += (ms)/1000; _ts.tv_nsec += ((ms)%1000)*1000000; \
        if (_ts.tv_nsec >= 1000000000) { _ts.tv_sec++; _ts.tv_nsec -= 1000000000; } \
        /* 返回语义与 Windows 版对齐:成功被唤醒=真值,超时=0(调用处以 !WAIT 判超时; \
           pthread_cond_timedwait 成功返 0/超时返错误码,方向相反,曾在此处反转) */ \
        _r = (pthread_cond_timedwait(c, m, &_ts) == 0); } \
    _r; })
#define XT_CHAN_COND_SIGNAL(c)   pthread_cond_signal(c)
#define XT_CHAN_COND_BROADCAST(c) pthread_cond_broadcast(c)
#endif

typedef struct {
    XTObject header;
    XTValue* buffer;
    size_t size;
    size_t capacity;
    size_t head;
    size_t tail;
    xt_chan_mutex_t mu;
    xt_chan_cond_t  recv_cv;  // 接收者等待条件
    xt_chan_cond_t  send_cv;  // 发送者等待条件
} XTChannel;

/**
 * @brief 网络 Socket 对象 (v0.2)
 */
typedef struct XTSocket {
    XTObject header;
    void* sock;       // 平台 socket 句柄 (SOCKET/int)
    int is_closed;    // 是否已关闭
    int is_listener;  // 是否为监听 socket
    int nb_set;       // 是否已置为非阻塞(fiber I/O 懒置位;阻塞路径靠 EWOULDBLOCK 重试兼容)
} XTSocket;

/**
 * @brief 流式文件句柄 (批次二;ARC 回收时自动 fclose)
 */
typedef struct XTFile {
    XTObject header;
    FILE* fp;         // 平台文件句柄
    int readable;     // 打开模式含读
    int writable;     // 打开模式含写
    int closed;       // 是否已关闭(关闭幂等;回收时自动关闭)
} XTFile;

typedef struct XTProcess {
    XTObject header;
    FILE* input;
    int input_closed;
    int input_error;
    int waited;
    int wait_error;
    int exit_code;
    char error[256];
#ifdef _WIN32
    HANDLE process;
#else
    intptr_t process_id;
#endif
} XTProcess;

/**
 * @brief 通用外部句柄 (批次五;原生包用——payload 任意,ARC 回收时经析构钩子释放)
 * 例:SQLite 连接(dtor=sqlite3_close 包装)。dtor 为 NULL 时回收只放对象本体。
 */
typedef struct XTHandle {
    XTObject header;
    void* payload;            // 外部资源指针(如 sqlite3*)
    void (*dtor)(void*);      // 析构钩子(回收时调用;NULL 则无)
} XTHandle;

/**
 * @brief 创建通用外部句柄(批次五)
 */
XTHandle* xt_handle_new(void* payload, void (*dtor)(void*));

/**
 * @brief 装箱整数结构 (较少直接使用，优先使用标记指针)
 */
typedef struct {
    XTObject header;
    int64_t value;
} XTInt;

/**
 * @brief 字符串结构
 */
typedef struct {
    XTObject header;
    char* data;           ///< 字符数组 (UTF-8)
    size_t length;        ///< 字符串字节长度
    size_t capacity;      ///< data 堆缓冲的分配容量(仅非 arena;0 = 不可原地追加)
    uint8_t data_in_arena; ///< 标志位：data 是否由 Arena 分配 (不可 free)
} XTString;

/**
 * @brief 动态数组结构
 *
 * 两种元素存储形态(由 elem_kind 区分):
 *   - XT_ARRAY_KIND_BOXED: elements 存 XTValue(装箱形态),容量 capacity;
 *   - XT_ARRAY_KIND_F64:   f64_data 存连续 double,容量 f64_capacity;elements 为 NULL。
 *
 * 字段顺序与编译器发射的 %XTArray 类型逐字段对应(编译.xt 的 小数数组 快路径
 * 直接按偏移 load double)。改字段顺序必须同步改编译器类型定义。
 */
typedef struct {
    XTObject header;
    void** elements;          ///< 元素数组 (存储 XTValue;f64 形态为 NULL)
    size_t length;            ///< 当前元素个数
    size_t capacity;          ///< 装箱元素容量
    uint8_t elements_in_arena; ///< 标志位：elements/f64_data 是否由 Arena 分配 (不可 free/realloc)
    double* f64_data;         ///< 小数数组的连续 double 缓冲
    size_t f64_capacity;      ///< 小数数组容量
    uint8_t elem_kind;        ///< XT_ARRAY_KIND_*
} XTArray;

#define XT_ARRAY_KIND_BOXED 0 ///< elements[] 存装箱 XTValue
#define XT_ARRAY_KIND_F64   1 ///< f64_data[] 存连续 double

/**
 * @brief 字典条目结构 (哈希链表节点)
 */
typedef struct XTDictEntry {
    XTValue key;
    XTValue value;
    struct XTDictEntry* next;
} XTDictEntry;

/**
 * @brief 字典结构 (基于哈希表)
 */
typedef struct {
    XTObject header;
    XTDictEntry** buckets; ///< 哈希桶数组
    size_t size;           ///< 键值对总数
    size_t capacity;       ///< 桶的数量
} XTDict;

/**
 * @brief 类实例结构 (与 XTDict 内存兼容以便支持动态属性)
 */
typedef struct {
    XTObject header;
    XTDictEntry** buckets; ///< 哈希桶 (兼容 XTDict)
    size_t size;           ///< 属性数量 (兼容 XTDict)
    size_t capacity;       ///< 桶容量 (兼容 XTDict)
    void* class_ptr;       ///< 指向类元数据的指针
} XTInstance;

/**
 * @brief 结果容器结构 (用于错误处理)
 */
typedef struct {
    XTObject header;
    int32_t is_success; ///< 是否成功 (1-成功, 0-失败)
    int32_t padding;    ///< 64位对齐填充
    void* value;        ///< 成功时的返回值
    void* error;        ///< 失败时的错误信息
} XTResult;

// --- 运行时核心接口 ---

/// 初始化运行时环境 (如设置控制台编码)
void xt_init();

/// 初始化并获取命令行参数
void xt_init_args(int argc, char** argv);
XTValue xt_get_args();
/// 系统.参数个数/取参数/取参数值/有参数?(内置命令行参数封装)
XTValue xt_sys_arg_count(XTValue unused);
XTValue xt_sys_arg_at(XTValue index_val);
XTValue xt_sys_arg_value(XTValue key_val);
XTValue xt_sys_arg_has(XTValue key_val);
/// 系统.步进调度() → 空:非阻塞单步泵(UI/NUI 帧循环等主线程自有循环驱动 fiber)
XTValue xt_sys_step(XTValue unused);

/// 打印各种类型的值到标准输出
void xt_print_int(int64_t val);
void xt_print_string(XTString* str);
void xt_print_bool(int val);
void xt_print_float(double val);
void xt_print_value(XTValue val); 

// --- stdio 传输原语(LSP over stdio 等管道协议;Windows 下惰性切二进制模式) ---
/// 从 stdin 精确读取 n 字节(阻塞;EOF 未读满返 空)
XTValue xt_stdin_read_n(XTValue n_val);
/// 原样写 stdout(不加换行,写后 flush)
XTValue xt_stdout_write(XTValue s_val);
/// 原样写 stderr(stdio 协议下的日志通道)
XTValue xt_stderr_write(XTValue s_val);

// --- TUI 控制台后端(字符流 库 Windows 读键路径;非 Windows 为 stub) ---
/// 进轮询模式:Windows 设置控制台模式,返 1=成功/0=无控制台;非 Windows 恒 0
XTValue xt_tui_enter(void);
/// 恢复进入前控制台模式;可重复调用;非 Windows no-op
void xt_tui_leave(void);
/// 读 TUI 输入并翻译为 VT 字节流;每次返恰好 0 或 1 字节:
/// ""=超时心跳,单字节串=一个字节,空=终端不可用(非 Windows stub 恒返 "")
XTValue xt_tui_read_n(XTValue timeout_ms);

/// 启动子进程并返回标准输入可写的进程句柄(结果容器)
XTValue xt_process_start(XTValue cmd_val);
XTValue xt_process_write(XTValue process_val, XTValue content_val);
XTValue xt_process_flush(XTValue process_val);
XTValue xt_process_close_input(XTValue process_val);
/// 等待子进程;.成功 表示等待操作成功,.值 为实际退出码
XTValue xt_process_wait(XTValue process_val);

/// 执(命令[, 超时毫秒]) 的底层捕获实现(Windows: CreateProcessW 管道/POSIX: 进程组)
/// 超时毫秒 <=0 = 不超时;返回 1=已捕获(可能非零退出),0=启动/捕获失败。
/// out_data 由 malloc 分配、调用方 free;out_len 不含 NUL。
int xt_process_exec_capture(const char* command, int64_t timeout_ms,
                            char** out_data, size_t* out_len, int* exit_code,
                            int* timed_out, char* error, size_t error_size);

// --- 对象创建与管理 ---

/// 创建一个新的整数 (标记指针)
XTValue xt_int_new(int64_t val);
/// 创建一个新的浮点数对象
void* xt_float_new(double val);
/// 创建一个新的布尔值 (常量)
XTValue xt_bool_new(int val);
/// 创建一个函数对象
XTValue xt_func_new(void* func_ptr);

/// 从 C 字符串创建 XT 字符串
XTString* xt_string_new(const char* data);
/// 创建指定长度的字符串
XTString* xt_string_new_len(const char* data, size_t len);
/// 字面量字符串缓存(M2 P0):cache 为每个 @str.N 对应的 i64 缓存槽;
/// 首次创建并置 IMMORTAL,后续返回同一对象(编译器生成的字符串字面量/成员键走这里)。
XTValue xt_string_literal_len(const char* data, size_t len, int64_t* cache);
/// Unicode 码点 → UTF-8 字符串(输入框收 获字符 码点用)
XTValue xt_string_from_codepoint(XTValue cp_val);
/// 从单个字符创建 XT 字符串
XTString* xt_string_from_char(char c);
XTValue xt_string_get_char(XTValue str_val, int64_t index);
XTValue xt_string_get_byte(XTValue str_val, int64_t byte_index);
XTValue xt_string_byte_length(XTValue str_val);
XTValue xt_string_char_count(XTValue str_val);
XTValue xt_string_to_hex_string(XTValue str_val);
XTString* xt_string_next_char(XTString* s, int64_t* offset);

/// URL 百分号编码(RFC 3986:unreserved 直通,其余按 UTF-8 字节转 %XX 大写)
XTValue xt_url_encode(XTValue str_val);
/// URL 百分号解码(%XX → 原字节,'+' 原样保留;转义非法/结果非 UTF-8 明确报错退出)
XTValue xt_url_decode(XTValue str_val);
/// 字节流 → 字符串(UTF-8 严格校验;非法字节或非字节输入明确报错退出)
XTValue xt_bytes_to_string(XTValue bytes_val);

/// 创建指定容量的空数组
XTValue xt_array_new(size_t capacity);
/// 创建指定容量的空 小数数组(连续 double 缓冲)
XTValue xt_array_f64_new(size_t capacity);
/// 向 小数数组 末尾追加原生 double(不装箱)
void xt_array_f64_append(XTValue arr_val, double value);
/// 读取 小数数组 下标处的原生 double(越界返 0.0,负索引按既有诊断)
double xt_array_f64_get(XTValue arr_val, XTValue index_val);
/// 写入 小数数组 下标处的原生 double(越界忽略,负索引按既有诊断)
void xt_array_f64_set(XTValue arr_val, XTValue index_val, double value);
void xt_f64array_bad_hard(void);
// 字节集拼接/清空（#175，#173 的追加字节集出口）
void xt_bytes_append_bytes(XTValue dst, XTValue src);
void xt_bytes_clear(XTValue bytes_val);
// 字节预置(n)：长度 n、内容全 0（#138）
XTValue xt_bytes_preset(XTValue length_val);
// 字节视图：零拷贝窗口（#175）；结束位置 -1 表示到源末尾
XTValue xt_bytes_view(XTValue bytes_val, XTValue start_val, XTValue end_val);
XTValue xt_bytes_view_length(XTValue view_val);
XTValue xt_bytes_view_get(XTValue view_val, XTValue index_val);
XTValue xt_bytes_view_set(XTValue view_val, XTValue index_val, XTValue byte_val);
XTValue xt_bytes_view_read_le(XTValue view_val, XTValue offset_val, XTValue width_val);
XTValue xt_bytes_view_write_le(XTValue view_val, XTValue offset_val, XTValue value_val, XTValue width_val);
// 定长小端读写（#175）：n=1..8；读返回无符号值（超出 62 位报错），写返回布尔
XTValue xt_bytes_read_le(XTValue bytes_val, XTValue offset, XTValue width);
XTValue xt_bytes_write_le(XTValue bytes_val, XTValue offset, XTValue value, XTValue width);
// FFT 专用 C 内核：参数必须是 小数数组；不做 elem_kind/长度检查（显式 unsafe 接口）
int64_t xt_fft4096_f64(XTValue re_arr, XTValue im_arr, XTValue cos_arr, XTValue sin_arr);
/// 向数组末尾追加元素
void xt_array_append(XTValue arr_val, XTValue element);
void xt_array_set(XTValue arr_val, XTValue index_val, XTValue value);
void xt_array_remove(XTValue arr_val, XTValue index_val);
void xt_array_insert(XTValue arr_val, XTValue index_val, XTValue value);
XTValue xt_array_contains(XTValue arr_val, XTValue element);
XTValue xt_array_find(XTValue arr_val, XTValue element);
XTString* xt_array_join(XTValue arr_val, XTString* sep);
/// 编译器输出行连接(M2 P2):元素以 "\n"+sep 连接并在末尾补 "\n",一次分配;
/// 参数为数组 XTValue 与分隔串 XTValue(字),返回 XTString*(字)。
XTString* xt_array_join_lines(XTValue arr_val, XTValue sep_val);
XTValue xt_array_slice(XTValue arr_val, XTValue start_val);
/// 数组.截取(起, 止):左闭右开,负数 end 表示到末尾(issue #184)
XTValue xt_array_slice_range(XTValue arr_val, int64_t start, int64_t end);
XTValue xt_array_range(XTValue start_val, XTValue end_val);

/// 创建指定容量的空字典
XTValue xt_dict_new(size_t capacity);
/// 设置字典中的键值对
void xt_dict_set(XTValue dict_val, XTValue key, XTValue value);
/// 编译器变量类型表的撤销日志快照(仅 Arena 字典):begin 记录后续 set/remove 的旧值,
/// rollback 按逆序撤销并弹出该快照;用于 if 分支类型细化恢复,避免整表复制。
void xt_dict_snapshot_begin(XTValue dict_val);
void xt_dict_snapshot_rollback(XTValue dict_val);
/// 编译器块级删除键(避免 GSC 不支持 字典.删 方法):直接调用 xt_dict_remove。
void xt_dict_del_key(XTValue dict_val, XTValue key);
/// 获取字典中键对应的值
XTValue xt_dict_get(XTValue dict_val, XTValue key);
/// 检查字典是否包含特定键
int xt_dict_contains(XTValue dict_val, XTValue key);
void xt_dict_remove(XTValue dict_val, XTValue key);
XTValue xt_dict_keys(XTValue dict_val);
XTValue xt_dict_values(XTValue dict_val);
size_t xt_dict_size(XTValue dict_val);
size_t xt_array_length(XTValue arr_val);

/// 比较两个 XTValue 的大小/相等性
int xt_compare(XTValue a, XTValue b);

/// 创建新的 Result 对象
void* xt_result_new(int is_success, void* value, void* error);
/// 结果链路类型守卫:非 结果 对象调用 .接着/.否则 时明确报错退出(此前按 XTResult* 解引用直接段错误)
XTValue xt_result_guard(XTValue v, XTValue method_val);
/// 源文件编码体检:返回首个非法 UTF-8 字节偏移,全合法返回 -1
int64_t xt_utf8_invalid_offset(XTValue str_val);

/// 基础堆内存分配，带对象头初始化
void* xt_malloc(size_t size, uint32_t type_id);

// --- 内存管理 (引用计数) ---

/// 增加对象的引用计数
void xt_retain(XTValue val);
/// 减少对象的引用计数，若为 0 则释放
void xt_release(XTValue val);

// Arena 分配器
typedef struct XTArena XTArena;
/// C 内部按原始字节数创建 Arena(不经过玄铁标记整解码)
XTArena* xt_arena_new_raw(size_t size);
/// FFI 入口:大小参数按玄铁标记整(XTValue)接收并解码后分配
XTArena* xt_arena_new(XTValue size_val);
void* xt_arena_alloc(size_t size, uint32_t type_id);
/// 诊断/测试用:返回当前头块容量(标记整 XTValue);不对外提供用户 API
XTValue xt_arena_capacity(XTArena* arena);
/// 诊断/剖析用:记录编译阶段快照(名称为玄铁字符串,阶段名建议 ASCII);
/// 仅当环境变量 XT_ARENA_STATS=1 或 XT_ARENA_TRACE=1 时生效。
void xt_arena_mark(XTValue phase_val);
XTValue xt_arena_use(XTArena* arena);
XTValue xt_arena_destroy(XTArena* arena);
XTArena* xt_arena_disable(void);
void xt_arena_restore(XTArena* arena);
void xt_retain_forever(XTValue val);

// --- 类型转换与操作 ---

/// 将任意 XTValue 转换为 64 位整数表示
int64_t xt_to_int(XTValue val);
/// 将数值 XTValue 提取为 double(标记整/布尔/整对象/浮点对象;非数值返 0.0)
double xt_f64_of(XTValue val);
/// 浮点负号(前缀 "-" 的浮点落点)
XTValue xt_fneg(XTValue v);

// --- 运行时错误定位(#110)与硬错误可捕(#113) ---
/// 编译器错误守卫点写入源码位置;file 传 NULL/空串表示未知(清空)。位置缺失时诊断退化为旧格式。
void xt_error_set_file(const char* file);
void xt_error_set_loc(int32_t line, int32_t col);
/// 硬错误 handler:活动尝试块内 → 转为可捕异常(xt_exc_raise)并返回;无尝试块 → 打印诊断并 exit(1)
void xt_member_missing(XTValue name_val);
/// 注解数值返回的函数实际返回 空:硬错误(issue:空不应静默变 0)
void xt_empty_return_error(XTValue func_name_val);
void xt_member_unknown(XTValue name_val);
void xt_index_bad(XTValue val);
void xt_index_negative(int64_t index);
void xt_method_missing(XTValue name_val);
/// 硬错误 handler 的「永不返回」变体:即使存在活动尝试块也打印诊断并 exit(1)。
/// 供编译器在**不在本函数 尝试 块内**的守卫点发射(返回后继续使用无效值不安全,跨函数不捕捉)。
void xt_member_missing_hard(XTValue name_val);
void xt_member_unknown_hard(XTValue name_val);
void xt_index_bad_hard(XTValue val);
void xt_method_missing_hard(XTValue name_val);

// --- 尝试/捕捉 与类型判断 ---
/// 尝试入口(深度记账;轮询式捕捉,无 setjmp)
void xt_exc_begin(void);
/// 尝试/捕捉块出口(深度回退)
void xt_exc_end(void);
/// 是否有活动尝试块
int xt_exc_active(void);
/// 语句级轮询:本语句内是否有运行时故障被抛出
int xt_exc_poll(void);
/// 捕捉块入口清挂起标志
void xt_exc_clear(void);
/// 读取本次异常消息(装箱字符串)
XTValue xt_exc_message(void);
/// 类型判断(是 中缀):v 是否为 name 所指类型(兼容 GSC 类型别名)
int xt_is_type(XTValue v, XTValue name);
/// 显式转换为整数对象或标记指针
XTValue xt_convert_to_int(XTValue val);
/// 显式转换为浮点数对象
XTValue xt_convert_to_float(XTValue val);
/// 显式转换为字符串对象
XTValue xt_convert_to_string(XTValue val);

/// 连接两个字符串，返回新字符串
XTString* xt_string_concat(XTString* s1, XTString* s2);
/// 多操作数字符串拼接(M2 P2):count 个 XTValue 依次转字符串后一次性建结果串,
/// 避免 a & b & c 链每步产生中间字符串;count 后为 count 个 XTValue 变参。
XTValue xt_string_concat_values(int64_t count, ...);
/// 截取子字符串
XTString* xt_string_substring(XTString* s, int64_t start, int64_t end);
/// 检查字符串是否包含子串
int xt_string_contains(XTString* s, XTString* sub);
XTValue xt_string_split(XTValue str_val, XTValue sep_val);
XTValue xt_string_replace(XTValue str_val, XTValue old_val, XTValue new_val);
/// 剥空白(ASCII 空白:空格/\t/\n/\r/\f/\v):首尾 / 仅首 / 仅尾;返回新串(无可剥时复用原串)
XTValue xt_string_trim(XTValue str_val);
XTValue xt_string_trim_start(XTValue str_val);
XTValue xt_string_trim_end(XTValue str_val);
/// 将整数转换为字符串
XTString* xt_int_to_string(int64_t val);
/// 将任意对象转换为其字符串表示 (用于打印/插值)
XTString* xt_obj_to_string(XTValue val);

// --- 字节流操作 ---
XTValue xt_bytes_new(size_t capacity);
void xt_bytes_append(XTValue bytes, uint8_t b);

// --- 异步任务 ---
XTValue xt_task_new(XTValue result);
XTValue xt_wait(XTValue task_val);

// --- 通道操作 ---
XTValue xt_channel_new(size_t capacity);
void xt_channel_send(XTValue chan_val, XTValue val);
XTValue xt_channel_receive(XTValue chan_val);
// 阻塞版本：等待直到有数据/空间或超时
XTValue xt_channel_receive_blocking(XTValue chan_val, int timeout_ms);
int    xt_channel_send_blocking(XTValue chan_val, XTValue val, int timeout_ms);
// 多通道选择：返回最先就绪的通道索引，超时返回 -1
int    xt_channel_select(XTValue* channels, int count, int timeout_ms);
int    xt_channel_select_array(XTValue arr_val, int timeout_ms);

// --- Socket 操作（由 xt_net.c 实现）---
struct XTSocket;
void xt_net_close_obj(struct XTSocket* s);

// ---/// 核心网络与系统原语 (v0.16.4+) ---
XTValue xt_http_request(XTValue url_val);
// 第三个参数是绑定地址(XTString):空/0 时绑回环 127.0.0.1,对外须显式传 "0.0.0.0"
XTValue xt_listen(XTValue port_val, XTValue callback_val, XTValue addr_val);
XTValue xt_connect(XTValue addr_val);
XTValue xt_execute(XTValue cmd_val);
/// 执(命令, 超时毫秒):超时毫秒为 0/缺省走 xt_execute;>0 超时终止整棵子进程树并返回失败。
XTValue xt_execute_timeout(XTValue cmd_val, XTValue timeout_val);

/// C ABI 边界辅助(issue #164):C 字符串 ↔ XTString;字符串返回值由调用方 free
int64_t xt_cabi_string_new(const char* s);
char* xt_cabi_string_copy(int64_t val);
void xt_cabi_string_free(char* p);

/**
 * @brief 继承本进程控制台运行可执行文件并等待结束(编译器 `跑`/`pao` 指令用)
 *        与 执 的区别:不建管道、不隐藏窗口,子进程与本进程共用 stdin/stdout/stderr,可交互;返回退出码。
 */
void xt_run_inherit_exit(XTValue exe_val, XTValue args_val, XTValue cleanup_val);
XTValue xt_input(XTValue prompt_val);
XTValue xt_get_temp_path();
/// 当前工作目录绝对路径(UTF-8;语义同 pwd;取不到返空串)
XTValue xt_cwd();
/// 程序自身可执行文件绝对路径(取不到返空串)
XTValue xt_self_path();
/// 读环境变量(未设置返空串)
XTValue xt_env_get(XTValue name_val);

// --- JSON 支持 ---

/// 将对象序列化为 JSON 字符串
XTString* xt_json_serialize(XTValue val);
/// 将 JSON 字符串反序列化为玄铁对象。
/// 兼容契约(issue #146):空串 / 非法 JSON / JSON null 一律返回 空(三者不可区分)。
XTValue xt_json_deserialize(XTString* json_str);
/// 三态 JSON 反序列化(issue #145/#146):返回 结果 容器。
/// 成功: .成功=真、.值=解析值(合法 null → .值=空,仍算成功);
/// 失败: .成功=假、.错误=明确原因文本("空输入"/"非法 JSON"/"数值越界" 前缀)。
/// 语言层 v1 内建名:试解(文本);C ABI 符号为 xt_json_try_deserialize(i64)。
XTValue xt_json_try_deserialize(XTValue json_val);

// --- 文件 I/O 接口 ---

/// 读取文件内容，返回 Result 包装的字符串;编译期嵌入的资源优先命中
XTValue xt_file_read(XTValue path);
/// 读取磁盘文件(绕过编译期嵌入资源表);供 NUI 选择 {"外部": 真} 时使用
XTValue xt_file_read_external(XTValue path);
/// 编译器生成代码在入口登记编译期嵌入资源(路径字面量 → 只读字节数据)
void xt_embed_register(const char* path, const unsigned char* data, size_t len);
/// 查询编译期嵌入资源表:命中返回 1 并写出数据指针/长度;未命中返回 0
int xt_embed_lookup(const char* path, const unsigned char** out_data, size_t* out_len);
/// 写入内容到文件，返回 Result 包装的布尔值
XTValue xt_file_write(XTValue path, XTValue content);
XTValue xt_file_exists(XTValue path);
/// 文件.信息(路径) → 字典 {存在,是文件,是目录,类型,错误码,错误}
XTValue xt_file_info(XTValue path_val);
/// 文件.是文件?/是目录?(精确类型判定;不存在均为假)
XTValue xt_file_is_file(XTValue path_val);
XTValue xt_file_is_dir(XTValue path_val);

// --- 算术与位运算接口 (用于 Fallback/多态/重载支持) ---
XTValue xt_rt_add(XTValue a, XTValue b);
/// 自拼接专用(s = s + X):字符串原地追加优先,其余回退 xt_rt_add
XTValue xt_string_append(XTValue a, XTValue b);
/// 字面量直拼(s = s + "字面量"):零对象分配追加
XTValue xt_string_append_lit(XTValue a, const char* d, int64_t len);
XTValue xt_rt_sub(XTValue a, XTValue b);
XTValue xt_rt_mul(XTValue a, XTValue b);
XTValue xt_rt_div(XTValue a, XTValue b);
XTValue xt_rt_mod(XTValue a, XTValue b);
XTValue xt_bit_and(XTValue a, XTValue b);
XTValue xt_bit_or(XTValue a, XTValue b);
XTValue xt_bit_xor(XTValue a, XTValue b);
XTValue xt_bit_shl(XTValue a, XTValue b);
XTValue xt_bit_shr(XTValue a, XTValue b);

/// 检查两个对象是否相等
int xt_eq(XTValue a, XTValue b);

// --- 批次一:核心支持库扩充 ---
// 数学
XTValue xt_math_sign(XTValue v);
XTValue xt_math_tan(XTValue v);
XTValue xt_math_asin(XTValue v);
XTValue xt_math_acos(XTValue v);
XTValue xt_math_atan(XTValue v);
XTValue xt_math_log(XTValue v);
XTValue xt_math_exp(XTValue v);
XTValue xt_math_random_float(XTValue unused);
// 时间日期结构化(本地时区)
XTValue xt_time_parts(XTValue ts_val);
XTValue xt_time_format(XTValue ts_val, XTValue fmt_val);
XTValue xt_time_make(XTValue y, XTValue mo, XTValue d, XTValue h, XTValue mi, XTValue s);
XTValue xt_time_diff(XTValue a, XTValue b);
// 文件系统
XTValue xt_dir_make(XTValue path_val);
XTValue xt_dir_remove(XTValue path_val);
XTValue xt_dir_change(XTValue path_val);
XTValue xt_file_copy(XTValue src_val, XTValue dst_val);
XTValue xt_file_move(XTValue src_val, XTValue dst_val);
XTValue xt_file_size(XTValue path_val);
XTValue xt_file_mtime(XTValue path_val);
// 文本
XTValue xt_string_find(XTValue s_val, XTValue sub_val, XTValue start_val);
XTValue xt_string_rfind(XTValue s_val, XTValue sub_val);
XTValue xt_string_upper(XTValue s_val);
XTValue xt_string_lower(XTValue s_val);
XTValue xt_string_repeat(XTValue s_val, XTValue n_val);

// --- 批次二:流式文件读写(XTFile 句柄) ---
XTValue xt_file_open(XTValue path_val, XTValue mode_val);
XTValue xt_file_close(XTValue file_val);
XTValue xt_file_read_line(XTValue file_val);
XTValue xt_file_read_all(XTValue file_val);
XTValue xt_file_read_n(XTValue file_val, XTValue n_val);
XTValue xt_file_write_text(XTValue file_val, XTValue content_val);
XTValue xt_file_write_line(XTValue file_val, XTValue content_val);
XTValue xt_file_seek(XTValue file_val, XTValue off_val);
XTValue xt_file_seek_end(XTValue file_val);
XTValue xt_file_tell(XTValue file_val);
XTValue xt_file_length(XTValue file_val);
XTValue xt_file_eof(XTValue file_val);
XTValue xt_file_flush(XTValue file_val);

// --- 批次三:字节集扩展 + 数值格式化 ---
XTValue xt_bytes_from_string(XTValue str_val);
size_t xt_bytes_length(XTValue bytes_val);
XTValue xt_bytes_slice(XTValue bytes_val, XTValue start_val, XTValue end_val);
XTValue xt_bytes_find(XTValue bytes_val, XTValue sub_val, XTValue start_val);
XTValue xt_bytes_rfind(XTValue bytes_val, XTValue sub_val);
XTValue xt_bytes_replace(XTValue bytes_val, XTValue old_val, XTValue new_val);
XTValue xt_bytes_get(XTValue bytes_val, XTValue idx_val);
XTValue xt_bytes_set(XTValue bytes_val, XTValue idx_val, XTValue val_val);
XTValue xt_bytes_to_hex(XTValue bytes_val);
XTValue xt_bytes_split(XTValue bytes_val, XTValue sep_val);
XTValue xt_math_to_hex(XTValue v);
XTValue xt_math_to_oct(XTValue v);
XTValue xt_math_thousands(XTValue v, XTValue digits_val);
XTValue xt_math_to_rmb(XTValue v);

// --- 批次四:系统处理 ---
XTValue xt_sys_run(XTValue cmd_val);
XTValue xt_sys_clipboard_get(XTValue unused);
XTValue xt_sys_clipboard_set(XTValue content_val);
XTValue xt_sys_clipboard_clear(XTValue unused);
XTValue xt_sys_screen_w(XTValue unused);
XTValue xt_sys_screen_h(XTValue unused);
XTValue xt_sys_mouse_pos(XTValue unused);
XTValue xt_sys_os(XTValue unused);
XTValue xt_sys_boot_ms(XTValue unused);
XTValue xt_sys_beep(XTValue unused);
XTValue xt_sys_msgbox(XTValue content_val, XTValue title_val);
XTValue xt_ini_read(XTValue path_val, XTValue sec_val, XTValue key_val, XTValue def_val);
XTValue xt_ini_write(XTValue path_val, XTValue sec_val, XTValue key_val, XTValue val_val);

#endif
