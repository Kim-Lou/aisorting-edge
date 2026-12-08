#ifndef DISPATCHER_H
#define DISPATCHER_H

// ============================================================================
// Dispatcher:SortTask -> ValvePulse 时间轴 + 机械臂 stub(CSV 日志)。
// 设计见 docs/design.md §3.6 / §4.4 / §4.5。
// ============================================================================

#include <QDate>
#include <QFile>
#include <QMap>
#include <QObject>
#include <QTextStream>
#include <QVector>
#include <opencv2/core.hpp>

#include "pipeline/pipeline_types.h"
#include "config/runtime_config.h"

class Dispatcher : public QObject
{
    Q_OBJECT
public:
    explicit Dispatcher(QObject* parent = nullptr);
    ~Dispatcher() override;

    float dTime = 0;

public slots:
    void onSessionStart(const RuntimeConfig& cfg);
    void onSessionStop();
    void onSortTask(const SortTask& task, qint64 tCaptureMs);
    void onSpeedSample(const SpeedSample& s);

    // B3 修复:BoardWorker 告知某 trackId 的全部 pulse 都已发完,Dispatcher
    // 把对应 m_pending 条目释放(连同它持有的 cv::Mat mask 引用)。
    // 注:cancel 路径不走这里 — Dispatcher 自己触发的 cancel 不需要回执。
    void onPulsesCompleted(int trackId);

    // 现场调参热生效:更新 cfg.valveDistanceMm,影响后续 valveLineYbMm() 计算。
    // 已经在 m_pending 里的任务不重算(避免运行中的物体 tOpen 突变 → cancel/重发抖动)。
    // 调用方:MainWindow 的"皮带长度 ±5 cm"按钮。QueuedConnection 跨线程安全。
    void onSetValveDistanceMm(float mm);

signals:
    // -> BoardWorker
    void enqueuePulses(const QVector<ValvePulse>& pulses, int trackId);
    void cancelPulses(int trackId);
    // -> MainWindow(本期记日志 + CSV)
    void armStubDispatched(int trackId, int classId,
                           float posArmAXmm, float posArmAYmm,
                           float posArmBXmm, float posArmBYmm);
    void warning(const QString& msg);

private:
    // 计算 y_valve_line:与 TrackerWorker 同步口径。
    float valveLineYbMm() const;

    // 纯函数:按给定速度为某个 SortTask 计算 valve 时间轴。
    QVector<ValvePulse> computePulses(const SortTask& task, float speedMmPerMs) const;

    // B3 兜底(方案 A):估算 task 的后沿到达喷阀线相对 tCaptureMs 的偏移(ms)。
    // 用 task.currentSpeedMmPerMs(失效时 fallback 到 m_lastSpeed → nominal)。
    // 三者都 < kMinSpeedMmPerMs 时返回 LLONG_MAX,调用方走硬上限路径。
    // 注:返回相对偏移(不是绝对时刻),由 purgeStaleEntries 与 enqueuedAtMs
    // 复合判定 — 这样 tCaptureMs 在测试 / 离线回放里可以是"合成历史"值,
    // purge 仍按"任务在 m_pending 里待了多久"老化,行为稳定。
    qint64 estimateExpectedFlightMs(const SortTask& task) const;

    // B3 兜底(方案 A):扫 m_pending,把"在队中停留时长 > 估算飞行 + 余量" 的
    // 条目删掉。主路径仍是 onPulsesCompleted(方案 B),purge 只是防止
    // BoardWorker 信号丢失 / cancel 路径未回执导致的累积。
    // 在 onSortTask / onSpeedSample 末尾调用,无独立 timer,零额外资源。
    void purgeStaleEntries();

    // 机械臂 stub:把 belt 系的 xy 换算成每条机械臂的本地 xy。
    void dispatchArmStub(const SortTask& task);

    bool          m_sessionActive = false;
    RuntimeConfig m_cfg;
    SpeedSample   m_lastSpeed;
    // 上次触发 pending 重算时的速度基线。慢漂移阈值判定按"与基线比",
    // 而不是"与相邻样本比",防止小步长持续累积穿过阈值不被察觉。
    SpeedSample   m_recomputeBaseSpeed;

    // m_pending 值类型:SortTask 本体 + 入队时刻(B3 老化用)。
    // enqueuedAtMs 取自 pipeline::nowMs(),独立于 SortTask 自带的 tCaptureMs —
    // 后者在测试 / 离线回放里可能是合成历史值,但"在 m_pending 里待了多久"
    // 永远是真实物理时间。purgeStaleEntries 用此字段做老化基准。
    struct PendingEntry {
        SortTask task;
        qint64   enqueuedAtMs = 0;
    };

    // 已派发但尚未被 BoardWorker 完全执行的任务,key=trackId。
    // 仅保留"当前还能产出 pulse"的任务:空 pulse(如物体已越过喷阀线)不入 pending。
    QMap<int, PendingEntry>            m_pending;

    // arm stub CSV 文件句柄
    QFile*       m_armCsvFile = nullptr;
    QTextStream* m_armCsvStream = nullptr;
    QDate        m_armCsvDate;

    bool openArmCsv();
    void closeArmCsv();
};

#endif  // DISPATCHER_H
