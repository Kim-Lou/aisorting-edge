#ifndef TRACKER_WORKER_H
#define TRACKER_WORKER_H

// ============================================================================
// TrackerWorker:跨帧 mask IoU 关联 + 触发分拣判定。
// 设计见 docs/design.md §3.5 / §4。
//
// 线程模型:QObject + moveToThread。所有跨线程槽通过 QueuedConnection。
// ============================================================================

#include <QList>
#include <QObject>
#include <QQueue>
#include <QVector>

#include "pipeline/pipeline_types.h"
#include "config/runtime_config.h"

class TrackerWorker : public QObject
{
    Q_OBJECT
public:
    explicit TrackerWorker(QObject* parent = nullptr);
    ~TrackerWorker() override;

public slots:
    void onSessionStart(const RuntimeConfig& cfg);
    void onSessionStop();
    void onFrameInferred(const DetectedFrame& frame, QString pureName, qint64 tCaptureMs);
    void onSpeedSample(const SpeedSample& s);

    // 现场调参热生效:更新 cfg.fireImminentImageYRatio,影响下一帧 F1 触发判定。
    // 调用方:MainWindow 的"图片不识别物体范围 ±5 %"按钮。QueuedConnection 跨线程安全。
    void onSetFireImminentImageYRatio(float ratio);
    // 现场调参热生效:更新 cfg.valveDistanceMm,影响下一帧的 valveLineYb()
    // (跟 Dispatcher 那边的 onSetValveDistanceMm 同步生效)。
    void onSetValveDistanceMm(float mm);

signals:
    void sortTaskReady(const SortTask& task, qint64 tCaptureMs);
    void warning(const QString& msg);

    // R2 (§3.7):每一帧 onFrameInferred 处理结束后(无论是否触发分拣)无条件
    // 发出。bindings 与 frame.objs 一一对应,顺序按 detIndex 升序。
    // 用于离线仿真/可视化层标注"该帧每个 det 最终被合并/抑制成什么 trackId
    // 与 bestClassId",不参与生产路径决策。
    void frameAnnotationReady(qint64 tCaptureMs, QVector<DetTrackBinding> bindings);

private:
    static int count;
    // 把一个 DetectedObject 栅格化到 belt 系。
    // 返回值与 TrackedObject 的 maskBeltRaster/bboxBeltRasterPx 同语义。
    // 内部会读取 cfg 里的 realLength_mm / realWidth_mm / imgW / imgH / mmPerPx。
    void rasterizeToBelt(const DetectedObject& det,
                         int imgWidthPx, int imgHeightPx,
                         qint64 tCaptureMs,
                         cv::Mat& outMask,
                         cv::Rect& outBbox,
                         float& outAreaMm2);

    // 计算 mask IoU(均为 belt 栅格系,bbox 为全局栅格坐标)。
    static float maskIoU(const cv::Mat& maskA, const cv::Rect& bboxA,
                         const cv::Mat& maskB, const cv::Rect& bboxB);

    // 计算 mask coverage(containment ratio):|A∩B| / min(|A|,|B|)。
    // 物理含义:"较小那一侧 mask 有多大比例落在另一侧 mask 内"。
    // 与 maskIoU 配合用于"残缺帧 vs 完整帧"的关联场景(参见 §3.6 R1):
    //   - A 是 B 的子集 → coverage 接近 1,IoU 可能很低;
    //   - 用 max(IoU, coverage) 作打分,避免漏关联导致同物体被拆 track。
    // |A∩B|=0 时返回 0;退化输入(空 mask)返回 0。
    static float maskCoverage(const cv::Mat& maskA, const cv::Rect& bboxA,
                              const cv::Mat& maskB, const cv::Rect& bboxB);

    // 把一个 tracked / ghost 的 bbox 从其 tCaptureMs 外推到目标时间,
    // 只移动 bbox.y(belt 运动方向);mask 不动。
    cv::Rect extrapolateBbox(const cv::Rect& bbox, qint64 fromT, qint64 toT) const;

    // 根据配置构造 SortTask 并返回。
    SortTask makeSortTask(const TrackedObject& trk, int finalClassId) const;

    // 做一次已分拣池清理:把超过 valve 线 + pool_clear 的 ghost 丢弃。
    void purgeGhosts(qint64 nowMs);

    // 取当前速度(mm/ms);如果最近速度无效,返回 cfg 的 nominal。
    float currentSpeedMmPerMs() const;

    // 求 "y_valve_line_mm":喷阀线在 belt 系的 y 坐标。
    float valveLineYb() const;

    // PR-3.1 短窗口黑名单:F1 触发的轨迹在此窗口内,后续帧里同物体的再识别
    // 会被静默丢弃,防止"双喷"。生命周期短(默认 2 帧),命中阈值松一档
    // (默认 0.20),跟已分拣抑制池(0.30 / 长生命周期)互补。
    struct RecentlyFiredEntry {
        int      trackId           = -1;
        cv::Mat  maskBeltRaster;
        cv::Rect bboxBeltRasterPx;
        qint64   tCaptureMs        = 0;   // 触发那一刻轨迹快照对应的拍照时刻
        qint64   firedAtMs = 0;
        qint64   firedAtFrameSeq   = 0;   // 在跟踪模块第几帧触发的(m_frameSeq)
        int      finalClassId      = -1;  // 派发出去的类别,日志用
    };

    RuntimeConfig m_cfg;
    bool          m_sessionActive = false;

    QList<TrackedObject>           m_active;
    QList<DispatchedGhost>         m_ghosts;
    QQueue<RecentlyFiredEntry>     m_recentlyFiredBlacklist;   // PR-3.1
    SpeedSample                    m_lastSpeed;          // valid=false 表示还没拿到过速度
    int                            m_nextTrackId   = 1;
    bool                           m_firstFrame    = true;
    float                          m_mmPerPx       = 2.0f;
    qint64                         m_frameSeq      = 0;        // PR-3.1 sessionStart 时清零,
                                                               // 每次 onFrameInferred 自增 1。
                                                               // 用作黑名单滑窗的"帧序"参考。
};

#endif  // TRACKER_WORKER_H
