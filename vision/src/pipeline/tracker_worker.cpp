#include "pipeline/tracker_worker.h"

#include <QDebug>
#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>

#include "infra/logger.h"
#include "pipeline/pipeline_clock.h"

#include <QDateTime>
int TrackerWorker::count = 1;
namespace {

// 关联候选打分:
//   score = max(iou, coverage),既兼顾"两帧大致一致 (IoU 高)",也兼顾
//   "一帧残缺一帧完整,A 几乎是 B 的子集 (coverage 高)"。详见 §3.6 R1。
//   贪心阶段也按 score 降序排,保证"高度相似 (高 IoU 或高 coverage) 的对"
//   优先抢占 trackId,避免被 IoU 中等但 coverage 弱的对抢先。
struct AssocCandidate {
    float score;     // = max(iou, coverage),用于阈值判断 + 贪心排序
    float iou;       // 保留诊断用
    float coverage;  // 同上
    int   detIdx;
    int   trkIdx;
};

// 取 classAreaAcc 中累计面积最大的 classId;空 / 全 0 时返回 -1。
static int argmaxClassArea(const QHash<int, float>& acc)
{
    int   best     = -1;
    float bestArea = 0.0f;
    for (auto it = acc.constBegin(); it != acc.constEnd(); ++it) {
        if (it.value() > bestArea) {
            bestArea = it.value();
            best     = it.key();
        }
    }
    return best;
}

// 在同一全局栅格坐标系下合并两个二值 mask，输出 union mask + union bbox。
static void mergeMasksUnion(const cv::Mat& maskA, const cv::Rect& bboxA,
                            const cv::Mat& maskB, const cv::Rect& bboxB,
                            cv::Mat& outMask, cv::Rect& outBbox)
{
    // 如果 A 和 B 的 bbox 都无效（面积 <= 0），说明没有可合并的目标，
    // 直接清空输出并返回。
    if (bboxA.area() <= 0 && bboxB.area() <= 0) {
        outMask.release();
        outBbox = cv::Rect();
        return;
    }

    // 如果 A 无效或 maskA 为空，则直接输出 B。
    // clone() 是深拷贝，避免后续修改影响原始 mask。
    if (bboxA.area() <= 0 || maskA.empty()) {
        outMask = maskB.clone();
        outBbox = bboxB;
        return;
    }

    // 如果 B 无效或 maskB 为空，则直接输出 A。
    if (bboxB.area() <= 0 || maskB.empty()) {
        outMask = maskA.clone();
        outBbox = bboxA;
        return;
    }

    // 计算 A 和 B 的并集矩形。
    // "|" 运算符表示求两个 Rect 的最小包围区域。
    // uni 就是能够完整覆盖 A 和 B 的总区域。
    const cv::Rect uni = bboxA | bboxB;

     // 如果并集区域无效，则输出空结果。
    if (uni.area() <= 0) {
        outMask.release();
        outBbox = cv::Rect();
        return;
    }

    // 创建一个新的全黑 mask，大小为并集区域。
    // merged 的坐标系以 uni 左上角为原点。
    // CV_8UC1 表示单通道 uint8 二值图。
    cv::Mat merged(uni.height, uni.width, CV_8UC1, cv::Scalar(0));

    // 计算 A 在 merged 中应该放置的位置。
    // 因为 merged 的原点是 uni.x / uni.y，
    // 所以需要减去 uni 的偏移量。
    const cv::Rect dstA(bboxA.x - uni.x, bboxA.y - uni.y, bboxA.width, bboxA.height);

    // 计算 B 在 merged 中对应的位置。
    const cv::Rect dstB(bboxB.x - uni.x, bboxB.y - uni.y, bboxB.width, bboxB.height);

    // 将 maskA 合并到 merged 的 dstA 区域中。
    // bitwise_or 相当于：
    // merged(dstA) = merged(dstA) OR maskA
    // 因为 merged 初始全黑，所以第一次相当于直接拷贝。
    cv::bitwise_or(merged(dstA), maskA, merged(dstA));

    // 将 maskB 合并到 merged 的 dstB 区域中。
    // 如果 A 和 B 有重叠区域，则 OR 后仍为前景。
    // 最终得到的是两个 mask 的并集。
    cv::bitwise_or(merged(dstB), maskB, merged(dstB));

    // 再做一次 threshold 二值化。
    // 任何 >0 的值都会变成 1，
    // 保证输出是标准二值 mask（0/1）。
    cv::threshold(merged, outMask, 0, 1, cv::THRESH_BINARY);

    // 输出最终并集 bbox。
    outBbox = uni;
}

}  // namespace

TrackerWorker::TrackerWorker(QObject* parent) : QObject(parent) {}
TrackerWorker::~TrackerWorker() = default;

void TrackerWorker::onSessionStart(const RuntimeConfig& cfg)
{
    m_cfg           = cfg;
    m_mmPerPx       = cfg.maskRasterMmPerPx > 0.1f ? cfg.maskRasterMmPerPx : 2.0f;
    m_active.clear();
    m_ghosts.clear();
    m_recentlyFiredBlacklist.clear();
    m_frameSeq      = 0;
    m_lastSpeed     = {};
    m_nextTrackId   = 1;
    m_firstFrame    = true;
    m_sessionActive = true;
    LOG_INFO(QString("TrackerWorker sessionStart mm_per_px=%1 iou_th=%2 miss_x=%3 upd_y=%4 "
                     "f1_ratio=%5 bl_frames=%6 bl_th=%7")
             .arg(m_mmPerPx).arg(cfg.iouThreshold)
             .arg(cfg.missFramesX).arg(cfg.updateFramesY)
             .arg(cfg.fireImminentImageYRatio)
             .arg(cfg.recentFiredBlacklistFrames)
             .arg(cfg.recentFiredBlacklistThreshold));
}

void TrackerWorker::onSessionStop()
{
    m_sessionActive = false;
    m_active.clear();
    m_ghosts.clear();
    m_recentlyFiredBlacklist.clear();
    m_firstFrame = true;
}

void TrackerWorker::onSpeedSample(const SpeedSample& s)
{
    // last-good-value hold:仅有效样本覆盖。编码器偶发短帧 / 超时会以
    // s.valid=false 上报,若直接覆盖会让 m_lastSpeed 翻回 invalid,
    // currentSpeedMmPerMs() 随即回退到 nominal,引起跨线程速度跳变与
    // 关联 / F1 外推用错速度(B1)。故失败样本只让 BoardWorker 端
    // 的连续失败计数 + 告警去暴露,这里保留最近一次有效值。

    // [TIMING] P3 速度样本到达 tracker 的时刻 — 配合 boardcontrol.cpp 的
    // "speedSample emit" 与 dispatcher 的 "disp recv speed" 三角对照,
    // 可以量出"广播路径上 tracker 与 dispatcher 拿到 m_lastSpeed 的相位差"。
    LOG_INFO(QString("[TIMING] trk recv speed tNow=%1 valid=%2 sMs=%3 v=%4")
             .arg(pipeline::nowMs())
             .arg(s.valid ? 1 : 0)
             .arg(s.tMs)
             .arg(s.speedMmPerMs, 0, 'f', 4));

    if (!s.valid) return;
    m_lastSpeed = s;
}

void TrackerWorker::onSetFireImminentImageYRatio(float ratio)
{
    // 现场调参:钳到 [0, 1],下一帧 onFrameInferred 的 F1 判定立刻用新值。
    const float clamped = std::max(0.0f, std::min(1.0f, ratio));
    m_cfg.fireImminentImageYRatio = clamped;
    LOG_INFO(QString("TrackerWorker onSetFireImminentImageYRatio: applied %1")
             .arg(clamped));
}

void TrackerWorker::onSetValveDistanceMm(float mm)
{
    // 现场调参:钳到 [50, 5000] mm。影响 valveLineYb() — 下一帧外推 ghost 抑制
    // 池 / F1 触发线判定均会用新值;ghost 中已有的条目不动,自然随抑制流程
    // 老化。Dispatcher 那边已经做过同口径更新。
    const float clamped = std::max(50.0f, std::min(5000.0f, mm));
    m_cfg.valveDistanceMm = clamped;
    LOG_INFO(QString("TrackerWorker onSetValveDistanceMm: applied %1 mm")
             .arg(clamped));
}

float TrackerWorker::currentSpeedMmPerMs() const
{
    if (m_lastSpeed.valid) return m_lastSpeed.speedMmPerMs;
    // 兜底:采用 nominal_speed_m/s。m/s 与 mm/ms 数值相同。
    return m_cfg.nominalSpeedMs;
}

float TrackerWorker::valveLineYb() const
{
    // y_valve_line = img_bottom_yb + valve_distance_mm
    // img_bottom_yb = 原点前端 + realWidthMm (图像最底端在 belt 系 y 方向的大小)
    // 简化:tOrigin 时相机底边 = real_width_mm;之后 +valve_distance_mm
    return m_cfg.realWidthMm + m_cfg.valveDistanceMm;
}

void TrackerWorker::rasterizeToBelt(const DetectedObject& det,
                                    int imgWidthPx, int imgHeightPx,
                                    qint64 tCaptureMs,
                                    cv::Mat& outMask,
                                    cv::Rect& outBbox,
                                    float& outAreaMm2)
{
    (void)tCaptureMs;  // 栅格化出来的 bbox 语义 = "tCapture 时刻相机视野内的物理坐标 (image-lab mm)"

    // 1. 像素 bbox -> 物理 bbox(mm,image-lab 系)
    const float pxToMmX = m_cfg.realLengthMm / static_cast<float>(std::max(1, imgWidthPx));
    const float pxToMmY = m_cfg.realWidthMm  / static_cast<float>(std::max(1, imgHeightPx));

    const float bbox_xb_mm = det.bboxPx.x * pxToMmX;
    const float bbox_yb_mm = det.bboxPx.y * pxToMmY;
    const float bbox_w_mm  = det.bboxPx.width  * pxToMmX;
    const float bbox_h_mm  = det.bboxPx.height * pxToMmY;

    LOG_INFO(QString(
                 "\n"
                 "Before rasterizeToBelt"
                 "time        : %1\n"
                 "========== 物理坐标 BBox MM ==========\n"
                 "x           : %2 mm\n"
                 "y           : %3 mm\n"
                 "width       : %4 mm\n"
                 "height      : %5 mm\n"
                 "\n"
                 "========== outMask 信息 ==========\n"
                 "rows        : %6\n"
                 "cols        : %7\n"
                 "channels    : %8\n"
                 "type        : %9\n"
                 "depth       : %10\n"
                 "total pixel : %11\n"
                 "====================================="
                 )
                 .arg(QDateTime::currentDateTime()
                      .toString("yyyy-MM-dd hh:mm:ss.zzz"))
                 .arg(bbox_xb_mm, 0, 'f', 3)
                 .arg(bbox_yb_mm, 0, 'f', 3)
                 .arg(bbox_w_mm,  0, 'f', 3)
                 .arg(bbox_h_mm,  0, 'f', 3)
                 .arg(outMask.rows)
                 .arg(outMask.cols)
                 .arg(outMask.channels())
                 .arg(outMask.type())
                 .arg(outMask.depth())
                 .arg(outMask.total()));

    // 关键约定:栅格化只把像素换算为"该帧采图瞬间的 image-lab mm",不再叠加
    // "tCapture - tOrigin" 的 belt 位移。原实现会在这里预先加上一次位移,
    // 随后 extrapolateBbox 又按 (toT - fromT) 再加一次,造成跨帧 IoU 对不齐。
    // 本处与 extrapolateBbox 必须保持"单一位移口径":
    //   bbox_at(t) = rasterize(det, tCapture) + speed * (t - tCapture)

    // 2. 栅格化 bbox
    const int gx = static_cast<int>(std::round(bbox_xb_mm / m_mmPerPx));
    const int gy = static_cast<int>(std::round(bbox_yb_mm / m_mmPerPx));
    const int gw = std::max(1, static_cast<int>(std::round(bbox_w_mm / m_mmPerPx)));
    const int gh = std::max(1, static_cast<int>(std::round(bbox_h_mm / m_mmPerPx)));
    outBbox = cv::Rect(gx, gy, gw, gh);

    // 4. mask 栅格化:把原 mask(bbox 尺寸)按物理比例 resize 到 (gw, gh)
    if (det.maskPx.empty()) {
        // 没 mask 时,全 1 填充 bbox
        outMask = cv::Mat(gh, gw, CV_8UC1, cv::Scalar(1));
    } else {
        cv::Mat resized;
        cv::resize(det.maskPx, resized, cv::Size(gw, gh), 0, 0, cv::INTER_NEAREST);
        // 保证二值
        cv::threshold(resized, outMask, 0, 1, cv::THRESH_BINARY);
    }

    outAreaMm2 = cv::countNonZero(outMask) * (m_mmPerPx * m_mmPerPx);
}

// 计算两个二值 mask 的 IoU（Intersection over Union，交并比）
//
// 注意：
// 1. maskA / maskB 并不是整张图大小，而是各自 bbox 内部的小 mask。
// 2. bboxA / bboxB 是 mask 在“全局图像坐标系”中的位置。
// 3. 该函数用于判断：
//    两个 mask 在空间上是否属于同一个物体。
//
// 返回值：
// 0.0 ~ 1.0
//
// 越接近 1：
//     两个 mask 越重合，越可能是同一个物体。
//
// 越接近 0：
//     两个 mask 越不相关。
float TrackerWorker::maskIoU(const cv::Mat& maskA, const cv::Rect& bboxA,
                             const cv::Mat& maskB, const cv::Rect& bboxB)
{
    // 计算两个二值 mask 的 IoU（Intersection over Union，交并比）
    //
    // 注意：
    // 1. maskA / maskB 并不是整张图大小，而是各自 bbox 内部的小 mask。
    // 2. bboxA / bboxB 是 mask 在“全局图像坐标系”中的位置。
    // 3. 该函数用于判断：
    //    两个 mask 在空间上是否属于同一个物体。
    //
    // 返回值：
    // 0.0 ~ 1.0
    //
    // 越接近 1：
    //     两个 mask 越重合，越可能是同一个物体。
    //
    // 越接近 0：
    //     两个 mask 越不相关。
    const cv::Rect inter = bboxA & bboxB;

    // 没有交集，直接返回 0
    if (inter.area() == 0) return 0.0f;

    // “全局坐标 -> mask局部坐标”, 因为：inter 是全局图像坐标。
    // 但：maskA / maskB 是各自 bbox 内部的小图。所以必须把：
    // inter转换成：maskA 内部坐标 maskB 内部坐标
    // 计算：
    // inter 在 maskA 内部对应的 ROI 区域
    // 举例：
    // bboxA = (100,100,50,50)
    // inter = (120,120,20,20)
    // 那么：
    // localA = (20,20,20,20)
    // 意思是：inter 区域在 maskA 内部，从 (20,20) 开始。
    // 取各自 mask 里对应 inter 的子区域
    const cv::Rect localA(inter.x - bboxA.x, inter.y - bboxA.y,
                          inter.width, inter.height);
    // 同理：
    // 计算 inter 在 maskB 内部的位置
    const cv::Rect localB(inter.x - bboxB.x, inter.y - bboxB.y,
                          inter.width, inter.height);

    // 边界保护, 防止 ROI 越界导致 OpenCV 崩溃。
    // 如果 localA 超出 maskA 范围：OpenCV 会直接异常。
    // 判断 localA 是否越界
    if (localA.x < 0 || localA.y < 0 ||
        localA.x + localA.width  > maskA.cols ||
        localA.y + localA.height > maskA.rows) return 0.0f;

     // 判断 localB 是否越界
    if (localB.x < 0 || localB.y < 0 ||
        localB.x + localB.width  > maskB.cols ||
        localB.y + localB.height > maskB.rows) return 0.0f;

    // 提取：两个 mask 在交集区域中的部分
    // maskA 在交集区域中的 ROI
    cv::Mat subA = maskA(localA);

    // maskB 在交集区域中的 ROI
    cv::Mat subB = maskB(localB);

    // 用于保存：mask 交集结果
    cv::Mat andMat;

    // bitwise_and：逐像素 AND 运算
    // 只有：subA == 1 且 subB == 1的位置才保留。
    // 最终得到：两个 mask 真正重叠的区域。
    cv::bitwise_and(subA, subB, andMat);

    // 统计：AND 后非零像素数量
    // 即：mask 真正重叠的像素数
    // 这就是：intersection area（交集面积）
    const int interArea = cv::countNonZero(andMat);

    // 没有任何像素重叠, IoU = 0
    if (interArea == 0) return 0.0f;

    // 分别统计：maskA / maskB 的真实前景面积
    // countNonZero：统计非零像素个数
    // 即：mask 的真实面积
    const int areaA = cv::countNonZero(maskA);
    const int areaB = cv::countNonZero(maskB);

    // 并集面积公式：union = A + B - intersection
    // 集合论经典公式。
    const int uni   = areaA + areaB - interArea;
    if (uni <= 0) return 0.0f;

    // 返回 IoU
    // IoU = intersection / union
    // 范围：0.0 ~ 1.0
    return static_cast<float>(interArea) / static_cast<float>(uni);
}
float TrackerWorker::maskCoverage(const cv::Mat& maskA, const cv::Rect& bboxA,
                                  const cv::Mat& maskB, const cv::Rect& bboxB)
{
    // 计算两个 bbox 的相交区域（全局坐标系下）
    // inter 表示两个目标真正有重叠的区域
    const cv::Rect inter = bboxA & bboxB;

    // 如果完全没有交集，说明两个 mask 不可能重叠
    // 直接返回 0
    if (inter.area() == 0) return 0.0f;

    // inter 是全局坐标，但 maskA 内部坐标是以 bboxA 左上角为原点
    // 所以需要把 inter 转换成 maskA 内部的局部坐标
    const cv::Rect localA(inter.x - bboxA.x, inter.y - bboxA.y,
                          inter.width, inter.height);

    // 同理，把 inter 转换成 maskB 内部坐标
    const cv::Rect localB(inter.x - bboxB.x, inter.y - bboxB.y,
                          inter.width, inter.height);

    // 防止 localA 越界
    // 如果计算出的区域超出了 maskA 范围，直接返回 0
    if (localA.x < 0 || localA.y < 0 ||
        localA.x + localA.width  > maskA.cols ||
        localA.y + localA.height > maskA.rows) return 0.0f;

    // 防止 localB 越界
    if (localB.x < 0 || localB.y < 0 ||
        localB.x + localB.width  > maskB.cols ||
        localB.y + localB.height > maskB.rows) return 0.0f;

    // 从 maskA 中取出交集区域对应的子 mask
    cv::Mat subA = maskA(localA);

    // 从 maskB 中取出交集区域对应的子 mask
    cv::Mat subB = maskB(localB);

    // andMat 用来保存两个 mask 的重叠部分
    // bitwise_and 后，只有两个 mask 都为 1 的像素才会保留
    cv::Mat andMat;
    cv::bitwise_and(subA, subB, andMat);

    // 统计真正重叠的像素数量
    // 即两个目标实际重叠面积
    const int interArea = cv::countNonZero(andMat);

    // 如果重叠像素为 0，直接返回
    if (interArea == 0) return 0.0f;

    // 统计 maskA 的总前景面积
    const int areaA = cv::countNonZero(maskA);

    // 统计 maskB 的总前景面积
    const int areaB = cv::countNonZero(maskB);

    // 取两个目标中较小的那个面积
    // coverage 的核心思想：
    // “小目标有多少比例被另一个目标覆盖”
    const int smaller = std::min(areaA, areaB);

    // 防止除零
    if (smaller <= 0) return 0.0f;

    // 返回覆盖率
    // 举例：A面积=100,B面积=300,重叠=80
    // coverage = 80 / 100 = 0.8
    // 表示：小目标有 80% 被覆盖
    return static_cast<float>(interArea) / static_cast<float>(smaller);
}

cv::Rect TrackerWorker::extrapolateBbox(const cv::Rect& bbox, qint64 fromT, qint64 toT) const
{
    const float speed = currentSpeedMmPerMs();
    const float dy_mm = speed * static_cast<float>(toT - fromT);
    const int dy_px   = static_cast<int>(std::round(dy_mm / m_mmPerPx));
    return cv::Rect(bbox.x, bbox.y + dy_px, bbox.width, bbox.height);
}

SortTask TrackerWorker::makeSortTask(const TrackedObject& trk, int finalClassId) const
{
    SortTask t;
    t.trackId             = trk.trackId;
    t.finalClassId        = finalClassId;
    t.tCaptureMs          = trk.tCaptureMs;
    t.maskBeltRaster      = trk.maskBeltRaster.clone();
    t.bboxBeltRasterPx    = trk.bboxBeltRasterPx;
    t.currentSpeedMmPerMs = currentSpeedMmPerMs();

    LOG_INFO(QString("SORT_TASK trackId=%1 tCapture=%2 bbox=(%3,%4,%5x%6) speed=%7")
        .arg(t.trackId)
        .arg(t.tCaptureMs)
        .arg(t.bboxBeltRasterPx.x).arg(t.bboxBeltRasterPx.y)
        .arg(t.bboxBeltRasterPx.width).arg(t.bboxBeltRasterPx.height)
        .arg(t.currentSpeedMmPerMs, 0, 'f', 4));
    return t;
}

void TrackerWorker::purgeGhosts(qint64 nowMs)
{
    // 分拣线在 belt 坐标系里的 y:
    //   valve 模式 -> img_bottom + valve_distance
    //   arm   模式 -> img_bottom + arm_distance
    // img_bottom 的 yb = real_width_mm(栅格化时 tOrigin 相机底边对齐)。
    const float dispatchLineYb =
        (m_cfg.sorterMode == RuntimeConfig::SorterMode::Arm)
            ? (m_cfg.realWidthMm + m_cfg.armDistanceMm)
            : valveLineYb();
    const float clearExtra = m_cfg.dispatchedPoolClearMm;

    for (int i = m_ghosts.size() - 1; i >= 0; --i) {
        const cv::Rect nowBbox = extrapolateBbox(m_ghosts[i].bboxBeltRasterPx,
                                                 m_ghosts[i].tCaptureMs, nowMs);
        // bbox 在 belt 系里:y = trailing edge(远离分拣线),y+height = leading edge(先过线)。
        // ghost 只有在 trailing edge 也越过分拣线 + 清除距离后,才安全回收,
        // 保守多保留一会儿可抑制跨帧检测抖动引起的二次派发。
        const float yb_trail_mm = nowBbox.y * m_mmPerPx;
        if (yb_trail_mm > dispatchLineYb + clearExtra) {
            m_ghosts.removeAt(i);
        }
    }
}

// ============================================================================
// 主流程
// ============================================================================
void TrackerWorker::onFrameInferred(const DetectedFrame& frame, QString pureName, qint64 tCaptureMs)
{
    LOG_INFO(QString("**TrackerWorker::onFrameInferred tNow = %1").arg(pipeline::nowMs()));
    if (!m_sessionActive) return;

    // PR-3.1: 帧序号自增 + 黑名单滑窗过期清理。
    // 一进 onFrameInferred 就先做这两件事,后续判定/触发都用同一个 m_frameSeq。
    ++m_frameSeq;
    const int blacklistWindow = std::max(0, m_cfg.recentFiredBlacklistFrames);
    if (m_cfg.adaptiveBlacklist) {
        for (int i = m_recentlyFiredBlacklist.size() - 1; i >= 0; --i) {
            const auto& entry = m_recentlyFiredBlacklist.at(i);
            const auto box = extrapolateBbox(entry.bboxBeltRasterPx, entry.tCaptureMs, frame.tCaptureMs);
            if (box.y * m_mmPerPx > m_cfg.realWidthMm ||
                frame.tCaptureMs - entry.firedAtMs > m_cfg.blacklistMaxAgeMs)
                m_recentlyFiredBlacklist.removeAt(i);
        }
    }
    while (!m_cfg.adaptiveBlacklist && !m_recentlyFiredBlacklist.isEmpty() &&
           (m_frameSeq - m_recentlyFiredBlacklist.head().firedAtFrameSeq) >= blacklistWindow) {
        m_recentlyFiredBlacklist.dequeue();
    }
    LOG_INFO(QString("Before IoU time:%1")
             .arg(QDateTime::currentDateTime()
             .toString("yyyy-MM-dd hh:mm:ss.zzz")));
    // F4 / AC15:启动首帧里已经在视野的物体一律按"已分拣幽灵"处理,
    // 后续帧里它们被 IoU 抑制,不会形成新 track、也不会触发分拣。
    // 幽灵会随 extrapolate 自然推过喷阀线 + 清除距离,再由 purgeGhosts 回收。
    if (m_firstFrame) {
        m_firstFrame = false;
        QVector<DetTrackBinding> bindings;
        bindings.reserve(frame.objs.size());
        for (int i = 0; i < frame.objs.size(); ++i) {
            cv::Mat mask;
            cv::Rect bbox;
            float areaMm2 = 0.0f;

            LOG_INFO(QString("=TrackerWorker::onFrameInferred= first i = %1").arg(i));


            rasterizeToBelt(frame.objs[i],
                            frame.imgWidthPx, frame.imgHeightPx,
                            frame.tCaptureMs, mask, bbox, areaMm2);

            DispatchedGhost g;
            g.maskBeltRaster   = mask;
            g.bboxBeltRasterPx = bbox;
            g.tCaptureMs       = frame.tCaptureMs;
            g.finalClassId     = frame.objs[i].classId;  // 仅为日志可读
            m_ghosts.push_back(g);

            // R2:首帧 ghostify,无 trackId,bestClassId 取 det 自身
            DetTrackBinding b;
            b.detIndex          = i;
            b.trackId           = -1;
            b.bestClassId       = frame.objs[i].classId;
            b.suppressedByGhost = false;
            b.isNewTrack        = false;
            b.firstFrameGhost   = true;
            bindings.push_back(b);
        }
        LOG_INFO(QString("TrackerWorker first frame suppressed %1 objs as ghosts")
                 .arg(frame.objs.size()));
        emit frameAnnotationReady(frame.tCaptureMs, bindings);
        return;
    }

    const qint64 tNow = frame.tCaptureMs;

    // 1. 栅格化所有 det
    struct DetRaster {
        int         srcIdx;
        cv::Mat     mask;
        cv::Rect    bbox;
        float       areaMm2;
    };
    QVector<DetRaster> dets;
    dets.reserve(frame.objs.size());
    for (int i = 0; i < frame.objs.size(); ++i) {
        DetRaster dr;
        dr.srcIdx = i;

        LOG_INFO(QString("=TrackerWorker::onFrameInferred= second i = %1").arg(i));


        rasterizeToBelt(frame.objs[i],
                        frame.imgWidthPx, frame.imgHeightPx,
                        tNow, dr.mask, dr.bbox, dr.areaMm2);
        dets.push_back(dr);

        LOG_INFO(QString(
                     "\n"
                     "After rasterizeToBelt\n"
                     "time        : %1\n"
                     "========== 物理坐标 BBox MM ==========\n"
                     "x           : %2 mm\n"
                     "y           : %3 mm\n"
                     "width       : %4 mm\n"
                     "height      : %5 mm\n"
                     "\n"
                     "========== dr.mask 信息 ==========\n"
                     "rows        : %6\n"
                     "cols        : %7\n"
                     "channels    : %8\n"
                     "type        : %9\n"
                     "depth       : %10\n"
                     "total pixel : %11\n"
                     "====================================="
                     )
                     .arg(QDateTime::currentDateTime()
                          .toString("yyyy-MM-dd hh:mm:ss.zzz"))
                     .arg(dr.bbox.x)
                     .arg(dr.bbox.y)
                     .arg(dr.bbox.width)
                     .arg(dr.bbox.height)
                     .arg(dr.mask.rows)
                     .arg(dr.mask.cols)
                     .arg(dr.mask.channels())
                     .arg(dr.mask.type())
                     .arg(dr.mask.depth())
                     .arg(dr.mask.total()));

//        QString logText;

//        logText += QString("==TrackerWorker::onFrameInferred==bboxPx: "
//                           "x=%1, y=%2, width=%3, height=%4\n\n")
//                       .arg(dr.bbox.x)
//                       .arg(dr.bbox.y)
//                       .arg(dr.bbox.width)
//                       .arg(dr.bbox.height);

//        logText += QString("rows = %1\n").arg(dr.mask.rows);
//        logText += QString("cols = %1\n\n").arg(dr.mask.cols);

//        LOG_INFO(logText);
//        QString fileName = QString("mask_TrackerWorker_onFrameInferred/mask_TrackerWorker_onFrameInferred_%1.txt").arg(pureName);
//        QFile file(fileName);
//        if (file.open(QIODevice::WriteOnly |
//                      QIODevice::Text))
//        {
//            QTextStream out(&file);
//            out << "bboxPx: "
//                << "x=" << dr.bbox.x
//                << ", y=" << dr.bbox.y
//                << ", width=" << dr.bbox.width
//                << ", height=" << dr.bbox.height
//                << "\n\n";
//            out << "rows = "
//                << dr.mask.rows
//                << "\n";
//            out << "cols = "
//                << dr.mask.cols
//                << "\n\n";
//            for (int r = 0;
//                 r < dr.mask.rows;
//                 ++r)
//            {
//                for (int c = 0;
//                     c < dr.mask.cols;
//                     ++c)
//                {
//                    int value =
//                        dr.mask.at<uchar>(r, c);
//                    out << value;
//                    if (c != dr.mask.cols - 1)
//                    {
//                        out << "";
//                    }
//                }
//                out << "\n";
//            }
//            file.close();
//        }
    }



    // R2:为本帧每个 det 预占一个 binding 位,detIndex 与 dets 顺序一致。
    // 各分支(关联/ghost 抑制/新建)在自己处填字段,最后无条件 emit。
    QVector<DetTrackBinding> bindings(dets.size());
    for (int i = 0; i < dets.size(); ++i) bindings[i].detIndex = dets[i].srcIdx;

    // PR-3.1 黑名单预过滤:命中近期触发黑名单的 det 立刻标记并跳过后续所有
    // 步骤(关联、ghost、新建),防止 F1 触发后物体还在视野里时产生"双喷"。
    // 命中阈值 recentFiredBlacklistThreshold 默认 0.20,比抑制池阈值 0.30 略松,
    // 提高带速估错时的容差。同时滚动更新黑名单条目的 bbox / mask / tCaptureMs,
    // 让下一帧外推更准。
    QVector<bool> detBlacklisted(dets.size(), false);
    for (int di = 0; di < dets.size(); ++di) {
        for (int bi = 0; bi < m_recentlyFiredBlacklist.size(); ++bi) {
            auto& bl = m_recentlyFiredBlacklist[bi];
            const cv::Rect blAtNow = extrapolateBbox(bl.bboxBeltRasterPx, bl.tCaptureMs, tNow);
            const float blIou = maskIoU(dets[di].mask, dets[di].bbox,
                                         bl.maskBeltRaster, blAtNow);
            const float blCov = maskCoverage(dets[di].mask, dets[di].bbox,
                                              bl.maskBeltRaster, blAtNow);
            if (std::max(blIou, blCov) >= m_cfg.recentFiredBlacklistThreshold) {
                detBlacklisted[di] = true;
                bindings[di].trackId               = -1;
                bindings[di].bestClassId           = bl.finalClassId;
                bindings[di].suppressedByBlacklist = true;
                bindings[di].suppressedByGhost     = false;
                bindings[di].isNewTrack            = false;
                bindings[di].firstFrameGhost       = false;
                // 滚动更新黑名单条目,让下一帧外推从最新观测算起
                cv::Mat mergedMask;
                cv::Rect mergedBbox;
                mergeMasksUnion(dets[di].mask, dets[di].bbox,
                                bl.maskBeltRaster, blAtNow,
                                mergedMask, mergedBbox);
                bl.maskBeltRaster   = mergedMask;
                bl.bboxBeltRasterPx = mergedBbox;
                bl.tCaptureMs       = tNow;
                break;
            }
        }
    }

    // 2. 把每个活跃 track 的 bbox 外推到 tNow,构造候选集
    //    打分用 max(IoU, coverage),阈值复用 cfg.iouThreshold(详见 §3.6 R1)
    QVector<AssocCandidate> candidates;
    for (int di = 0; di < dets.size(); ++di) {
        if (detBlacklisted[di]) continue;   // PR-3.1 黑名单命中的不进关联
        for (int ti = 0; ti < m_active.size(); ++ti) {
            const cv::Rect trkBboxAtNow = extrapolateBbox(
                m_active[ti].bboxBeltRasterPx, m_active[ti].tCaptureMs, tNow);
            const float iou = maskIoU(dets[di].mask, dets[di].bbox,
                                      m_active[ti].maskBeltRaster, trkBboxAtNow);
            const float cov = maskCoverage(dets[di].mask, dets[di].bbox,
                                           m_active[ti].maskBeltRaster, trkBboxAtNow);
            const float score = std::max(iou, cov);
            if (score >= m_cfg.iouThreshold) {
                candidates.push_back({score, iou, cov, di, ti});
            }
        }
    }

    // 3. 贪心关联(按 score 降序,避免 coverage 高但 IoU 低的"残→全"对被抢)
    std::sort(candidates.begin(), candidates.end(),
              [](const AssocCandidate& a, const AssocCandidate& b) { return a.score > b.score; });
    QVector<bool> detUsed(dets.size(), false);
    QVector<bool> trkUsed(m_active.size(), false);
    for (const auto& c : candidates) {
        if (detUsed[c.detIdx] || trkUsed[c.trkIdx]) continue;
        auto& trk = m_active[c.trkIdx];
        const auto& det = frame.objs[dets[c.detIdx].srcIdx];

        // 关联成功后做历史 union 累积:把"旧 track 外推到当前时刻"与当前 det 融合。
        const cv::Rect trkBboxAtNow = extrapolateBbox(
            trk.bboxBeltRasterPx, trk.tCaptureMs, tNow);
        cv::Mat mergedMask;
        cv::Rect mergedBbox;
        mergeMasksUnion(dets[c.detIdx].mask, dets[c.detIdx].bbox,
                        trk.maskBeltRaster, trkBboxAtNow,
                        mergedMask, mergedBbox);

        // [TIMING] B3 一行合并日志 — 替代旧 multi-line dump
        // 监控 union 是否在跨帧累积中"膨胀失控"(常发生在速度估错时):
        //   det vs trk_extrap 偏离大 → merged 比单 det 大很多 → 后面 dispatcher 的
        //   leading edge 不再代表真物体头部。
        LOG_INFO(QString("[TIMING] trk merge tNow=%1 trackId=%2 dt=%3 speed=%4 "
                         "det=%5,%6,%7x%8 trk_extrap=%9,%10,%11x%12 "
                         "merged=%13,%14,%15x%16 iou=%17 cov=%18")
                 .arg(tNow).arg(trk.trackId)
                 .arg(tNow - trk.tCaptureMs)
                 .arg(currentSpeedMmPerMs(), 0, 'f', 4)
                 .arg(dets[c.detIdx].bbox.x).arg(dets[c.detIdx].bbox.y)
                 .arg(dets[c.detIdx].bbox.width).arg(dets[c.detIdx].bbox.height)
                 .arg(trkBboxAtNow.x).arg(trkBboxAtNow.y)
                 .arg(trkBboxAtNow.width).arg(trkBboxAtNow.height)
                 .arg(mergedBbox.x).arg(mergedBbox.y)
                 .arg(mergedBbox.width).arg(mergedBbox.height)
                 .arg(c.iou, 0, 'f', 3).arg(c.coverage, 0, 'f', 3));

        const int dy_px = trkBboxAtNow.y - trk.bboxBeltRasterPx.y;
        const int old_y = trk.bboxBeltRasterPx.y;
        const int old_h = trk.bboxBeltRasterPx.height;
        LOG_INFO(QString("MERGE trackId=%1 old_y=%2 old_h=%3 new_y=%4 new_h=%5 dy=%6 merged=%7")
            .arg(trk.trackId).arg(old_y).arg(old_h)
            .arg(dets[c.detIdx].bbox.y).arg(dets[c.detIdx].bbox.height)
            .arg(dy_px).arg(mergedBbox.height));

        trk.maskBeltRaster   = mergedMask;
        trk.bboxBeltRasterPx = mergedBbox;
        trk.tCaptureMs       = tNow;
        trk.updateCount     += 1;
        trk.missCount        = 0;
        trk.latestAreaMm2    = cv::countNonZero(trk.maskBeltRaster) * (m_mmPerPx * m_mmPerPx);
        // 类别投票:按面积加权
        trk.classAreaAcc[det.classId] = trk.classAreaAcc.value(det.classId, 0.0f)
                                      + dets[c.detIdx].areaMm2;



        detUsed[c.detIdx] = true;
        trkUsed[c.trkIdx] = true;

        // R2:关联成功后,bestClassId 取本 track 当前累计面积最大的类
        bindings[c.detIdx].trackId           = trk.trackId;
        bindings[c.detIdx].bestClassId       = argmaxClassArea(trk.classAreaAcc);
        bindings[c.detIdx].suppressedByGhost = false;
        bindings[c.detIdx].isNewTrack        = false;
        bindings[c.detIdx].firstFrameGhost   = false;
    }

    // 4. 未匹配 det:查已分拣池,否则新增 track
    //
    // PR-3.1: 黑名单命中的 det 仍然走 ghost 路径(让 ghost 池有机会做 union 更新,
    // 保持长生命周期抑制池的位置 / 形状最新),只是不允许新建 track。这样:
    //   - 已分拣抑制池仍按原口径(0.30) 抑制 + union 更新(现有测试不变)
    //   - 黑名单作为额外安全网:若 ghost 0.30 阈值过严漏掉,blacklist 0.20 兜底
    for (int di = 0; di < dets.size(); ++di) {
        if (detUsed[di]) continue;
        const auto& det = frame.objs[dets[di].srcIdx];

        // ghost 抑制命中口径同步升级为 max(IoU, coverage),
        // 与上面候选打分对称,避免"关联放过、抑制漏掉"造成的二次派发(§3.6 R1)。
        bool suppressed = false;
        int  hitGhostFinalClass = -1;
        for (int gi = 0; gi < m_ghosts.size(); ++gi) {
            auto& g = m_ghosts[gi];
            const cv::Rect gNow = extrapolateBbox(g.bboxBeltRasterPx, g.tCaptureMs, tNow);
            const float ghostIou = maskIoU(dets[di].mask, dets[di].bbox,
                                           g.maskBeltRaster, gNow);
            const float ghostCov = maskCoverage(dets[di].mask, dets[di].bbox,
                                                g.maskBeltRaster, gNow);
            if (std::max(ghostIou, ghostCov) >= m_cfg.iouThreshold) {
                // 与 ghost 命中时也做 union 累积,让抑制池跟随观测持续更新。
                cv::Mat mergedMask;
                cv::Rect mergedBbox;
                mergeMasksUnion(dets[di].mask, dets[di].bbox,
                                g.maskBeltRaster, gNow,
                                mergedMask, mergedBbox);
                g.maskBeltRaster   = mergedMask;
                g.bboxBeltRasterPx = mergedBbox;
                g.tCaptureMs       = tNow;
                suppressed         = true;
                hitGhostFinalClass = g.finalClassId;
                break;
            }
        }
        if (suppressed) {
            // R2:被 ghost 抑制,无 trackId,bestClassId 取 ghost 当年的 finalClassId
            bindings[di].trackId           = -1;
            bindings[di].bestClassId       = hitGhostFinalClass;
            bindings[di].suppressedByGhost = true;
            bindings[di].isNewTrack        = false;
            bindings[di].firstFrameGhost   = false;
            continue;
        }

        // PR-3.1: ghost 没命中(可能阈值 0.30 过严),但黑名单命中了 → 仍然不新建
        // track。bindings 在黑名单预过滤时已填好 suppressedByBlacklist=true。
        if (detBlacklisted[di]) continue;

        TrackedObject trk;
        trk.trackId          = m_nextTrackId++;
        trk.maskBeltRaster   = dets[di].mask;
        trk.bboxBeltRasterPx = dets[di].bbox;
        trk.tCaptureMs       = tNow;
        trk.updateCount      = 1;
        trk.missCount        = 0;
        trk.latestAreaMm2    = dets[di].areaMm2;
        trk.classAreaAcc[det.classId] = dets[di].areaMm2;
        m_active.push_back(trk);

        // R2:新建 track,首次仅一票,bestClassId = det.classId
        bindings[di].trackId           = trk.trackId;
        bindings[di].bestClassId       = det.classId;
        bindings[di].suppressedByGhost = false;
        bindings[di].isNewTrack        = true;
        bindings[di].firstFrameGhost   = false;
    }

    // 5. 未匹配 track:miss++。
    // 注意:此时 m_active 可能已经 push_back 过"未匹配 det 新建 track",
    // 导致 m_active.size() > trkUsed.size(),不能用 m_active.size() 作边界。
    // 新增 track 天然视为"刚匹配过",missCount 已初始化为 0,这里不再处理它们。
    for (int ti = 0; ti < trkUsed.size(); ++ti) {
        if (!trkUsed[ti]) m_active[ti].missCount += 1;
    }

    // 6. 触发判定(反向遍历以便删除)
    //
    // PR-3.1 F1(近阀触发):在原有 miss/update 条件之外加一条 "物体前沿过视野
    // y 方向 N% 即触发"。F1 用"按当前带速 + 距上次成功匹配的间隔"把物体前沿
    // 外推到此刻的真实位置,**因此识别推理 200–400 ms 期间的位移天然被算进去**,
    // 变速带速下也自动适配(带速越快物体越早撞这条线、触发越提前)。
    //
    // 触发时不仅入"已分拣抑制池"(原有长生命周期保护),也入"近期触发黑名单"
    // (PR-3.1 新增,短窗口 + 松阈值),防止本帧 F1 触发后物体还在视野里时
    // 后续帧产生"双喷"。
    for (int ti = m_active.size() - 1; ti >= 0; --ti) {
        auto& trk = m_active[ti];

        // F1 计算:把前沿外推到 pipeline::nowMs(),拿真实位置跟触发线比
        const float  speedNow            = currentSpeedMmPerMs();
        const qint64 dtSinceLastDet      = pipeline::nowMs() - trk.tCaptureMs;
        const float  yb_lead_atLastDet   = (trk.bboxBeltRasterPx.y + trk.bboxBeltRasterPx.height)
                                            * m_mmPerPx;
        const float  yb_lead_now         = yb_lead_atLastDet + speedNow * dtSinceLastDet;
        const float  triggerLineYb       = m_cfg.realWidthMm * m_cfg.fireImminentImageYRatio;
        const bool   fireImminent        = (yb_lead_now >= triggerLineYb);

        // 三条任意成立都触发:F1 近阀、miss 达阈、update 达阈
        if (!fireImminent &&
            trk.missCount   < m_cfg.missFramesX &&
            trk.updateCount < m_cfg.updateFramesY) continue;

        // 选 class:累计面积最大
        const int bestClass = argmaxClassArea(trk.classAreaAcc);

        qDebug()<<"bestClass:"<<bestClass;
        for (int id : m_cfg.enabledClassIds)
        {
            qDebug() << "enabled class:" << id;
        }

        // 品类过滤
        if (bestClass < 0 ||
            (!m_cfg.enabledClassIds.isEmpty() && !m_cfg.enabledClassIds.contains(bestClass))) {
            // [TIMING] E1 触发但因品类过滤被丢:也记一条,否则脚本统计触发计数会少一边
            LOG_INFO(QString("[TIMING] trigger DROP tNow=%1 trackId=%2 reason=%3 "
                             "bestClass=%4 miss=%5 update=%6")
                     .arg(pipeline::nowMs()).arg(trk.trackId)
                     .arg(fireImminent ? "F1" :
                          (trk.missCount >= m_cfg.missFramesX ? "miss" : "update"))
                     .arg(bestClass).arg(trk.missCount).arg(trk.updateCount));


            m_active.removeAt(ti);
            continue;
        }

        // [TIMING] E1 触发原因 + 关键状态量。后续脚本据此区分:
        //   F1 = 前沿越过 fireImminentImageYRatio × realWidthMm 那条线
        //   miss = 物体掉帧 ≥ missFramesX
        //   update = 关联次数 ≥ updateFramesY
        // dtSinceLastDet 越大说明本次触发用的 bbox 越"陈旧",误差越大。
        LOG_INFO(QString("[TIMING] trigger tNow=%1 trackId=%2 reason=%3 cls=%4 "
                         "yb_lead_now=%5 trigLine=%6 yb_lead_atLastDet=%7 "
                         "miss=%8 update=%9 dt=%10 speed=%11")
                 .arg(pipeline::nowMs()).arg(trk.trackId)
                 .arg(fireImminent ? "F1" :
                      (trk.missCount >= m_cfg.missFramesX ? "miss" : "update"))
                 .arg(bestClass)
                 .arg(yb_lead_now, 0, 'f', 1).arg(triggerLineYb, 0, 'f', 1)
                 .arg(yb_lead_atLastDet, 0, 'f', 1)
                 .arg(trk.missCount).arg(trk.updateCount)
                 .arg(dtSinceLastDet).arg(speedNow, 0, 'f', 4));

//        LOG_INFO(QString("Tracker-sortTaskReady-Count:%1 tNow=%2").arg(count).arg(pipeline::nowMs()));


        LOG_INFO(QString("**TrackerWorker::onFrameInferred sortTaskReady tNow = %1").arg(pipeline::nowMs()));
        emit sortTaskReady(makeSortTask(trk, bestClass), tCaptureMs);
        count++;

        DispatchedGhost g;
        g.maskBeltRaster   = trk.maskBeltRaster.clone();
        g.bboxBeltRasterPx = trk.bboxBeltRasterPx;
        g.tCaptureMs       = trk.tCaptureMs;
        g.finalClassId     = bestClass;
        m_ghosts.push_back(g);

        // PR-3.1: 触发的轨迹也入"近期触发黑名单"(短窗口、松阈值),
        // 跟抑制池互补 — 黑名单管头两帧的"贴身保镖",抑制池管长尾。
        RecentlyFiredEntry bl;
        bl.trackId          = trk.trackId;
        bl.maskBeltRaster   = trk.maskBeltRaster.clone();
        bl.bboxBeltRasterPx = trk.bboxBeltRasterPx;
        bl.tCaptureMs       = trk.tCaptureMs;
        bl.firedAtFrameSeq  = m_frameSeq;
        bl.finalClassId     = bestClass;
        bl.firedAtMs = tNow;
        if (m_cfg.adaptiveBlacklist && m_recentlyFiredBlacklist.size() >= m_cfg.blacklistMaxEntries)
            m_recentlyFiredBlacklist.dequeue();
        m_recentlyFiredBlacklist.enqueue(bl);

        m_active.removeAt(ti);
    }

    // 7. 清理已分拣池
    purgeGhosts(tNow);


    LOG_INFO(QString("After IoU time:%1")
             .arg(QDateTime::currentDateTime()
             .toString("yyyy-MM-dd hh:mm:ss.zzz")));
    // R2 (§3.7):无条件 emit,即便本帧 frame.objs 为空 / 全部命中 ghost
    emit frameAnnotationReady(tNow, bindings);
}
