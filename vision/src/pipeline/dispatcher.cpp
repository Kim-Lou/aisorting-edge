#include "pipeline/dispatcher.h"

#include <QDateTime>
#include <QFileInfo>
#include <QDir>
#include <algorithm>
#include <cmath>
#include <limits>

#include "infra/logger.h"
#include "pipeline/pipeline_clock.h"

#include <QDebug>

namespace {

// 最小速度保护:避免除零或超大时间窗口。1 mm/s = 1e-3 mm/ms。
constexpr float kMinSpeedMmPerMs = 1e-3f;

// B3 兜底:m_pending 条目"在队中时长 - 估算飞行时长 > 此余量"后视为过期。
// 1 s = 在 0.5 mm/ms 下 500 mm 行程,远超 actuationAdvance(典型 50 ms)
// 与单条 pulse 时长(典型 50 ms)之和。
constexpr qint64 kPurgeSafetyMs = 1000;

// B3 兜底:对启动后从未收到有效速度、task 内速度也无效的极端情况,按
// "enqueuedAtMs + 该上限"硬过期,防止异常路径下 m_pending 无限增长。
// 取值参考:realWidthMm 1270 + valveDistanceMm 上限 5000 = 6270 mm,
//          最慢实际带速 0.05 mm/ms → 飞行 125 s,
//          故 300 s 远超任何合理飞行时长但仍能在数分钟内收敛。
constexpr qint64 kPurgeHardCapMs = 300'000;  // 5 min

}  // namespace

Dispatcher::Dispatcher(QObject* parent) : QObject(parent) {}
Dispatcher::~Dispatcher()
{
    closeArmCsv();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
void Dispatcher::onSessionStart(const RuntimeConfig& cfg)
{
    m_cfg                 = cfg;
    m_lastSpeed           = {};
    m_recomputeBaseSpeed  = {};
    m_pending.clear();
    m_sessionActive = true;


    LOG_INFO(QString("Dispatcher sessionStart mode=%1 valve_distance=%2 min_cmd_interval=%3")
             .arg(cfg.sorterMode == RuntimeConfig::SorterMode::Valve ? "valve" : "arm")
             .arg(cfg.valveDistanceMm)
             .arg(cfg.valveMinCmdIntervalMs));
}

void Dispatcher::onSessionStop()
{
    // 取消所有尚在 BoardWorker 队列里的 pulse,避免 stop 后还弹阀。
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        emit cancelPulses(it.key());
    }
    m_pending.clear();
    m_lastSpeed          = {};
    m_recomputeBaseSpeed = {};
    m_sessionActive = false;
    closeArmCsv();
}

void Dispatcher::onSetValveDistanceMm(float mm)
{
    // 现场调参:不重算已 pending 的任务(避免运行中的物体 tOpen 突变),只
    // 影响后续新 SortTask 的 valveLineYbMm() 计算。idle 状态下也允许调,
    // 下一次 sessionStart 时被 cfg 覆盖前一直生效。
    const float clamped = std::max(50.0f, std::min(5000.0f, mm));
    m_cfg.valveDistanceMm = clamped;
    LOG_INFO(QString("Dispatcher onSetValveDistanceMm: applied %1 mm")
             .arg(clamped));
}

void Dispatcher::onSpeedSample(const SpeedSample& s)
{
    // last-good-value hold(配套 TrackerWorker::onSpeedSample):
    // 无效样本直接丢弃,不污染 m_lastSpeed,也不让 firstValid 判定翻转。
    //
    // 旧实现 `m_lastSpeed = s` 先于 `if (!s.valid) return;` 执行 →
    //   (B1) 偶发短帧把上一次真实速度擦掉,后续 SortTask 回落到 nominal,
    //        喷阀时刻偏数百毫秒;
    //   (B2) 下一个有效样本会被当作 firstValid,m_recomputeBaseSpeed 被
    //        重置成最新值并与 nominal 比 → 慢漂移累计检测被吞掉。

    // [TIMING] P3 dispatcher 收到速度样本的时刻 — 与 boardcontrol "speedSample emit"
    // 与 tracker "trk recv speed" 三角对照,可观测两份 m_lastSpeed 的相位差。
    LOG_INFO(QString("[TIMING] disp recv speed tNow=%1 valid=%2 sMs=%3 v=%4")
             .arg(pipeline::nowMs())
             .arg(s.valid ? 1 : 0)
             .arg(s.tMs)
             .arg(s.speedMmPerMs, 0, 'f', 4));

    if (!s.valid) return;

    const bool firstValid = !m_lastSpeed.valid;
    m_lastSpeed = s;

    // 速度重算判定。两种触发条件:
    //
    // 1. (B5) 首个有效速度样本 vs 启动时用的兜底速度 nominalSpeedMs。
    //    onSortTask 在 m_lastSpeed 还没收到时用 cfg.nominalSpeedMs 算时间表。
    //    如果首个真实速度与 nominal 偏差超阈,把之前用 nominal 派发的任务
    //    一次性纠正过来。
    //
    // 2. (B6) 后续样本 vs 上次重算时的基线。
    //    之所以不用"相邻样本"做判定:皮带慢加速 / 用户慢拧调速旋钮场景下,
    //    每一步偏差都很小(< 阈值),但累计可达 100% 以上,旧实现完全察觉不到。
    //    改成与"基线"(上次重算时的速度)比,使累计漂移到阈值时强制纠偏一次。
    bool needRecompute = false;
    const float thresh = std::max(1, m_cfg.valveSpeedRecalcPct) / 100.0f;
    if (firstValid) {
        // 首个有效样本无条件成为初始基线;之后慢漂移按"与该基线比"判断累计偏差。
        m_recomputeBaseSpeed = s;
        if (m_cfg.nominalSpeedMs >= kMinSpeedMmPerMs) {
            const float deltaToNominal = std::fabs(s.speedMmPerMs - m_cfg.nominalSpeedMs)
                                         / m_cfg.nominalSpeedMs;
            needRecompute = (deltaToNominal > thresh);
        }
    } else if (m_recomputeBaseSpeed.valid &&
               m_recomputeBaseSpeed.speedMmPerMs >= kMinSpeedMmPerMs) {
        const float delta = std::fabs(s.speedMmPerMs - m_recomputeBaseSpeed.speedMmPerMs)
                            / m_recomputeBaseSpeed.speedMmPerMs;
        needRecompute = (delta > thresh);
    }

    if (!needRecompute) return;

    // [TIMING] P3 速度突变 / 累计漂移触发重算 — 后续脚本可统计:
    //   每次重算的 base 与 new 差值、pending 任务数量、是否被 drop。
    // 重算路径与正常路径用同一个 computePulses,但会先 cancel 后 enqueue,
    // 物理阀有"短暂掉一拍 pulse"的风险,所以这条 log 也是"对位置精度的解释"。
    LOG_INFO(QString("[TIMING] disp recompute tNow=%1 base=%2 new=%3 deltaPct=%4 nPending=%5")
             .arg(pipeline::nowMs())
             .arg(m_recomputeBaseSpeed.speedMmPerMs, 0, 'f', 4)
             .arg(s.speedMmPerMs, 0, 'f', 4)
             .arg(m_recomputeBaseSpeed.valid && m_recomputeBaseSpeed.speedMmPerMs >= kMinSpeedMmPerMs
                  ? std::fabs(s.speedMmPerMs - m_recomputeBaseSpeed.speedMmPerMs)
                       / m_recomputeBaseSpeed.speedMmPerMs * 100.0f
                  : -1.0f, 0, 'f', 1)
             .arg(m_pending.size()));

    // 速度突变 / 累计漂移:对还有潜在未发完 pulse 的任务整体重算一次。
    // 重算后仍然为空(物体已彻底越过喷阀线)的任务,直接从 pending 移除。
    QVector<int> drop;
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
        const int trackId = it.key();
        emit cancelPulses(trackId);
        const QVector<ValvePulse> pulses = computePulses(it.value().task, s.speedMmPerMs);
        if (pulses.isEmpty()) {
            drop.push_back(trackId);
            continue;
        }
        emit enqueuePulses(pulses, trackId);
    }
    for (int id : drop) m_pending.remove(id);

    // 重算后更新基线;后续样本与此基线比,慢漂移会在累计达阈值时再触发。
    m_recomputeBaseSpeed = s;

    // B3 兜底:重算路径上顺手把过期(后沿早已过线 + 余量)条目清掉。
    purgeStaleEntries();
}

// ---------------------------------------------------------------------------
// SortTask 路由
// ---------------------------------------------------------------------------
void Dispatcher::onSortTask(const SortTask& task, qint64 tCaptureMs)
{
    LOG_INFO(QString("**Dispatcher::onSortTask tNow = %1").arg(pipeline::nowMs()));
    if (!m_sessionActive) return;

    if (m_cfg.sorterMode == RuntimeConfig::SorterMode::Arm) {
        dispatchArmStub(task);
        return;
    }

    // Valve 路径
    const float speed = m_lastSpeed.valid ? m_lastSpeed.speedMmPerMs
                                          : m_cfg.nominalSpeedMs;

    LOG_INFO(QString("**Dispatcher::onSortTask computePulses tNow=%1").arg(pipeline::nowMs()));
    LOG_INFO(QString("detectedFrameReady to computePulses=%1").arg(pipeline::nowMs() - tCaptureMs));
    const QVector<ValvePulse> pulses = computePulses(task, speed);

    if (pulses.isEmpty()) {
        // 物体已越过喷阀线或 mask 为空 → 不入 pending,也不派发。
        emit warning(QString("Dispatcher: empty pulse list for trackId=%1 (already past or empty mask)")
                     .arg(task.trackId));
        return;
    }

    m_pending.insert(task.trackId, PendingEntry{task, pipeline::nowMs()});

    // [TIMING] P0 dispatcher 即将把 enqueuePulses 推上 boardThread。
    // 与 boardcontrol "board recv enqueue" 配对可以量出"③⑥队列段"。
    // 与 task.tCaptureMs 配对可以量出"从相机采图到 board 收到时间表"全链路。
    LOG_INFO(QString("[TIMING] disp emit enqueue tNow=%1 trackId=%2 cls=%3 "
                     "nPulses=%4 firstTOpen=%5 lastTOpen=%6 tCapture=%7 speed=%8")
             .arg(pipeline::nowMs())
             .arg(task.trackId)
             .arg(task.finalClassId)
             .arg(pulses.size())
             .arg(pulses.first().tOpenMs)
             .arg(pulses.last().tOpenMs)
             .arg(task.tCaptureMs)
             .arg(speed, 0, 'f', 4));

    emit enqueuePulses(pulses, task.trackId);

    // B3 兜底:每次新任务进来顺手扫一次,把可能因信号丢失漏删的老条目清掉。
    // 复杂度 O(|pending|);稳态下 pending 规模被方案 B 控制在个位数 / 十位数,
    // 这里几乎是空扫。
    purgeStaleEntries();
}

// ---------------------------------------------------------------------------
// B3:BoardWorker 回执 / 兜底过期
// ---------------------------------------------------------------------------
void Dispatcher::onPulsesCompleted(int trackId)
{
    // 主路径(方案 B):BoardWorker 把某 trackId 全部 slot 都 sentClose 后,
    // 立刻 emit 此信号。Dispatcher 同步移除对应 m_pending 条目,释放它持有的
    // cv::Mat mask 引用,防止 m_pending 在长会话中单调累积(B3)。
    //
    // 幂等:trackId 不在 m_pending 中也无所谓(可能刚被 onSpeedSample 重算后
    // drop 掉、或刚被 purgeStaleEntries 清掉)。
    m_pending.remove(trackId);
}

qint64 Dispatcher::estimateExpectedFlightMs(const SortTask& task) const
{
    const float m       = (m_cfg.maskRasterMmPerPx > 0.1f) ? m_cfg.maskRasterMmPerPx : 2.0f;
    const float valveY  = valveLineYbMm();
    const float bbox_yb_min = task.bboxBeltRasterPx.y * m;
    const float dy_tail = valveY - bbox_yb_min;
    if (dy_tail <= 0.0f) {
        // 后沿在快照时刻已过线(理论上 computePulses 会返回空、不入 pending,
        // 但留个保险:0 偏移 → enqueuedAtMs 之后立刻过期)。
        return 0;
    }
    float speed = task.currentSpeedMmPerMs;
    if (speed < kMinSpeedMmPerMs) {
        speed = (m_lastSpeed.valid ? m_lastSpeed.speedMmPerMs : m_cfg.nominalSpeedMs);
    }
    if (speed < kMinSpeedMmPerMs) {
        // 三个来源都没有合理速度 — 无法估算,返回 LLONG_MAX
        // 让 purgeStaleEntries 走硬上限路径(kPurgeHardCapMs)。
        return std::numeric_limits<qint64>::max();
    }
    return static_cast<qint64>(std::round(dy_tail / speed));
}

void Dispatcher::purgeStaleEntries()
{
    const qint64 nowMs = pipeline::nowMs();
    auto it = m_pending.begin();
    while (it != m_pending.end()) {
        const qint64 elapsed = nowMs - it.value().enqueuedAtMs;
        const qint64 flight  = estimateExpectedFlightMs(it.value().task);
        const bool expired =
            (flight == std::numeric_limits<qint64>::max())
                ? (elapsed > kPurgeHardCapMs)            // 速度无法估,走硬上限(5 min)
                : (elapsed > flight + kPurgeSafetyMs);   // 正常路径:在队中超出估算飞行 + 1 s
        if (expired) {
            it = m_pending.erase(it);
        } else {
            ++it;
        }
    }
}

// ---------------------------------------------------------------------------
// 算法:喷阀预计算(design.md §4.4)
// ---------------------------------------------------------------------------
float Dispatcher::valveLineYbMm() const
{
    // 必须与 TrackerWorker 保持一致。PR4 简化:realWidthMm + valveDistanceMm。
    return m_cfg.realWidthMm + m_cfg.valveDistanceMm;
}

QVector<ValvePulse> Dispatcher::computePulses(const SortTask& task, float speedMmPerMs) const
{
    QVector<ValvePulse> result;
    if (speedMmPerMs < kMinSpeedMmPerMs) return result;
    if (task.maskBeltRaster.empty()) return result;
    if (m_cfg.valveTotalChannels <= 0 || m_cfg.valveBoards <= 0 ||
        m_cfg.valveChannelsPerBoard <= 0) return result;

    const float m       = (m_cfg.maskRasterMmPerPx > 0.1f) ? m_cfg.maskRasterMmPerPx : 2.0f;
    const float valveY  = valveLineYbMm();
    const float chanW   = (m_cfg.valveXMaxMm - m_cfg.valveXMinMm)
                          / static_cast<float>(std::max(1, m_cfg.valveTotalChannels));
    if (chanW <= 0.0f) return result;

    // bbox 在 belt 系 mm。belt 的 y 轴沿运动方向递增,所以 bbox 里
    // yb_max 一侧(bb.y + bb.height) 是物体"前沿"(先到喷阀线),
    // yb_min 一侧(bb.y) 是"后沿"(最后到达)。
    const cv::Rect& bb      = task.bboxBeltRasterPx;
    const float bbox_yb_min = bb.y * m;                        // 后沿
    const float bbox_yb_max = (bb.y + bb.height) * m;          // 前沿
    const float bbox_xb_min = bb.x * m;

    // 前沿 / 后沿到喷阀线的剩余距离(mm)。
    const float dy_head = valveY - bbox_yb_max;    // 前沿剩余
    const float dy_tail = valveY - bbox_yb_min;    // 后沿剩余
    if (dy_tail < 0) {
        // 后沿已过喷阀线 → 物体全部越过,不再出 pulse。
        return result;
    }

    const qint64 tHead = task.tCaptureMs + static_cast<qint64>(std::round(dy_head / speedMmPerMs));
    const qint64 tTail = task.tCaptureMs + static_cast<qint64>(std::round(dy_tail / speedMmPerMs));
    if (tTail <= tHead) return result;

    // 头部留白面积(按 "前沿侧" 的行往后累积)
    const cv::Mat& mask = task.maskBeltRaster;
    const int totalArea = cv::countNonZero(mask);
    if (totalArea <= 0) return result;
    const int skipArea  = static_cast<int>(std::round(totalArea * (m_cfg.valveHeadSkipRatio + dTime)));

    // 沿 mask 从前沿(最后一行,mask.rows-1)向后沿扫描,
    // 累积到 >= skipArea 时该行作为 "开阀起始行"。
    int row_open_start = mask.rows - 1;
    int cum = 0;
    for (int r = mask.rows - 1; r >= 0; --r) {
        cum += cv::countNonZero(mask.row(r));
        if (cum >= skipArea) { row_open_start = r; break; }
    }
    // 该行对应的 belt yb(mask 在 bbox 局部,行 r=0 对应 bb.y = 后沿最近一侧)
    const float yb_open = (bb.y + row_open_start) * m;
    const float dy_open = valveY - yb_open;
    if (dy_open < 0) {
        // 留白后已越过喷阀线,物体太小或算不出 pulse
        return result;
    }
    const qint64 tOpenStart = task.tCaptureMs + static_cast<qint64>(std::round(dy_open / speedMmPerMs));

    // [TIMING] P2 head_skip / tOpenStart 的算路径,把所有中间量打出来,
    // 现场可对照 SortTask 的 bbox 反推 leading edge 是否合理、row_open_start
    // 是否被 mask union 后变形过的 mask 推到不该去的位置。
    LOG_INFO(QString("[TIMING] compute trackId=%1 mask=%2x%3 totalArea=%4 skipArea=%5 "
                     "row_open=%6 yb_lead=%7 yb_open=%8 dy_open=%9 valveY=%10 "
                     "speed=%11 tCapture=%12 tOpenStart=%13 tHead=%14 tTail=%15")
             .arg(task.trackId)
             .arg(mask.cols).arg(mask.rows)
             .arg(totalArea).arg(skipArea)
             .arg(row_open_start)
             .arg(bbox_yb_max, 0, 'f', 1)
             .arg(yb_open, 0, 'f', 1)
             .arg(dy_open, 0, 'f', 1)
             .arg(valveY, 0, 'f', 1)
             .arg(speedMmPerMs, 0, 'f', 4)
             .arg(task.tCaptureMs)
             .arg(tOpenStart).arg(tHead).arg(tTail));

    // 单次触发:每个物体在 row_open_start 那一行经阀线时打一组 pulse(可能
    // 跨多块阀板各一条),pulse 持续 valveOpenDurationMs;**不再沿物体后段
    // 滚动扫描**(替代旧的"滚动投影"),与 head_skip_ratio=30% 的语义配套:
    // 阀只打物体头 30% 之后那个截面瞬间,物体后续 70% mask 不再喷。
    //
    // 由此 valveMinCmdIntervalMs 的同板合并机制在单 task 内不再触发(只产
    // 生一行 pulse),保留代码框架但循环最多跑一次。
    const int openDurMs = std::max(1, m_cfg.valveOpenDurationMs);

    bool emittedOnce = false;
    for (qint64 t = tOpenStart; t < tTail && !emittedOnce; t += openDurMs) {
        // 该时刻 belt 上"喷阀线对应物体的位置":valveY - 物体前沿已走过的距离。
        // 因为前沿初始在 bbox_yb_max,经过 dt 后前沿到 bbox_yb_max + speed*dt。
        // 喷阀线 y = valveY 对应 mask 内的行 = valveY - (bbox_yb_min + speed*dt - 0)
        const float obj_tail_yb  = bbox_yb_min + speedMmPerMs * (t - task.tCaptureMs);
        const float local_y_mm   = valveY - obj_tail_yb;  // 相对 mask 底部的 y
        const int   local_row    = static_cast<int>(std::round(local_y_mm / m));
        if (local_row < 0 || local_row >= mask.rows) continue;

        // 该行非零列 -> xb -> channel -> board/mask
        QMap<int, quint16> boardMask;
        const uchar* rowPtr = mask.ptr<uchar>(local_row);
        for (int c = 0; c < mask.cols; ++c) {
            if (!rowPtr[c]) continue;
            const float xb_mm = bbox_xb_min + c * m;
            if (xb_mm < m_cfg.valveXMinMm || xb_mm > m_cfg.valveXMaxMm) continue;
            const int chanIdx = static_cast<int>(
                std::floor((xb_mm - m_cfg.valveXMinMm) / chanW));
            if (chanIdx < 0 || chanIdx >= m_cfg.valveTotalChannels) continue;

            // boardId: 1..boards
            const int boardId = chanIdx / m_cfg.valveChannelsPerBoard + 1;
            const int bitPos  = chanIdx % m_cfg.valveChannelsPerBoard;
            if (boardId < 1 || boardId > m_cfg.valveBoards) continue;
            boardMask[boardId] |= static_cast<quint16>(1u << bitPos);
        }

        if (boardMask.isEmpty()) continue;  // 该行无阀阵列覆盖,试下一 t

        for (auto it = boardMask.constBegin(); it != boardMask.constEnd(); ++it) {
            ValvePulse p;
            p.tOpenMs     = t;
            p.tCloseMs    = t + openDurMs;
            p.boardId     = static_cast<quint8>(it.key());
            p.channelMask = it.value();
            result.push_back(p);
        }
        emittedOnce = true;   // 单次触发 — 物体后段不再扫描
    }
    QString str;

    // 当前时间
    QString currentTime =
        QDateTime::currentDateTime()
        .toString("yyyy-MM-dd hh:mm:ss.zzz");

    str += QString("========== %1 ==========\n")
               .arg(currentTime);

    for (const auto& pulse : result)
    {
        QString maskBin =
            QString("%1")
            .arg(pulse.channelMask,
                 9,
                 2,
                 QChar('0'));

        str += QString(
            "tOpenMs=%1, "
            "tCloseMs=%2, "
            "boardId=%3, "
            "channelMask=0x%4, "
            "bin=%5\n")
            .arg(pulse.tOpenMs)
            .arg(pulse.tCloseMs)
            .arg(pulse.boardId)
            .arg(pulse.channelMask, 4, 16, QChar('0'))
            .arg(maskBin);
    }

//    qDebug() << str;

    LOG_INFO(str);


    return result;
}

// ---------------------------------------------------------------------------
// Arm stub
// ---------------------------------------------------------------------------
void Dispatcher::dispatchArmStub(const SortTask& task)
{
    const float m       = (m_cfg.maskRasterMmPerPx > 0.1f) ? m_cfg.maskRasterMmPerPx : 2.0f;
    const cv::Rect& bb  = task.bboxBeltRasterPx;
    const float cx_mm   = (bb.x + bb.width  * 0.5f) * m;
    const float cy_mm   = (bb.y + bb.height * 0.5f) * m;

    auto toArm = [](float xb, float yb, float ox, float oy, int sx, int sy,
                    float& outX, float& outY) {
        outX = sx * (xb - ox);
        outY = sy * (yb - oy);
    };
    float aX = 0.0f, aY = 0.0f, bX = 0.0f, bY = 0.0f;
    toArm(cx_mm, cy_mm, m_cfg.armAOriginXMm, m_cfg.armAOriginYMm,
          m_cfg.armAXSign, m_cfg.armAYSign, aX, aY);
    toArm(cx_mm, cy_mm, m_cfg.armBOriginXMm, m_cfg.armBOriginYMm,
          m_cfg.armBXSign, m_cfg.armBYSign, bX, bY);

    if (!m_armCsvStream || m_armCsvDate != QDate::currentDate()) {
        if (!openArmCsv()) {
            LOG_ERROR(QString("Dispatcher: arm_stub_csv open failed path=%1")
                      .arg(m_cfg.armStubCsv));
        }
    }

    if (m_armCsvStream) {
        *m_armCsvStream << QDateTime::currentDateTime().toString(Qt::ISODateWithMs)
                        << ',' << task.trackId
                        << ',' << task.finalClassId
                        << ',' << cx_mm << ',' << cy_mm
                        << ',' << aX    << ',' << aY
                        << ',' << bX    << ',' << bY
                        << '\n';
        m_armCsvStream->flush();
    }
    emit armStubDispatched(task.trackId, task.finalClassId, aX, aY, bX, bY);
}

// ---------------------------------------------------------------------------
// arm_stub.csv
// ---------------------------------------------------------------------------
bool Dispatcher::openArmCsv()
{
    closeArmCsv();
    if (m_cfg.armStubCsv.isEmpty()) return false;

    QFileInfo info(m_cfg.armStubCsv);
    const QDate today = QDate::currentDate();
    QDir dir(info.dir().filePath(today.toString("yyyyMMdd")));
    if (!dir.exists()) dir.mkpath(".");

    const QString fileName = info.fileName().isEmpty()
                                 ? QStringLiteral("arm_stub.csv")
                                 : info.fileName();
    m_armCsvFile = new QFile(dir.filePath(fileName));
    if (!m_armCsvFile->open(QIODevice::Append | QIODevice::Text)) {
        delete m_armCsvFile;
        m_armCsvFile = nullptr;
        return false;
    }
    m_armCsvDate = today;
    m_armCsvStream = new QTextStream(m_armCsvFile);
    // 若文件为空,写表头
    if (m_armCsvFile->size() == 0) {
        *m_armCsvStream << "ts_iso,trackId,classId,cx_mm,cy_mm,armA_x,armA_y,armB_x,armB_y\n";
        m_armCsvStream->flush();
    }
    return true;
}

void Dispatcher::closeArmCsv()
{
    if (m_armCsvStream) {
        m_armCsvStream->flush();
        delete m_armCsvStream;
        m_armCsvStream = nullptr;
    }
    if (m_armCsvFile) {
        m_armCsvFile->close();
        delete m_armCsvFile;
        m_armCsvFile = nullptr;
    }
    m_armCsvDate = QDate();
}
