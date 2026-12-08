#ifndef RUNTIME_CONFIG_H
#define RUNTIME_CONFIG_H

// ============================================================================
// 运行时配置:由 MainWindow 在任务启动时从 config.ini 读取一次,
// 通过 sessionStart(cfg) 信号下发给所有 worker。worker 本地保存副本,
// 运行中不再回读文件。
// 字段命名/分组与 docs/design.md §5 一致。
// ============================================================================

#include <QString>
#include <QVector>
#include <QSet>
#include <QMetaType>

struct ClassButton
{
    QString name;   // 中文可读
    int     classId = -1;
};

struct RuntimeConfig
{
    // ---- camera ----
    QString cameraIp       = "192.168.1.30";
    int     cameraHwFps    = 60;
    bool    cameraYFlip    = false;
    float   realLengthMm   = 1520.0f;  // 图像 x 方向对应物理宽度
    float   realWidthMm    = 1270.0f;  // 图像 y 方向对应物理长度

    // ---- model & yolo ----
    QString modelPath             = "/opt/models/yolov8seg.rknn";
    int     modelInputSize        = 1024;
    int     modelTopkClassCount   = 80;     // 兼容 top-k 布局的兜底
    float   confThreshold         = 0.25f;
    float   nmsThreshold          = 0.45f;
    bool    drawOverlay           = true;   // 是否给 UI 发带 mask/box/label 的 overlay 图
    QVector<ClassButton> classButtons;

    // ---- pipeline ----
    int     softFps                 = 2;
    float   iouThreshold            = 0.30f;
    int     missFramesX             = 2;
    int     updateFramesY           = 10;
    float   dispatchedPoolClearMm   = 200.0f;
    float   maskRasterMmPerPx       = 2.0f;
    int     tickIntervalMs          = 5;
    // PR-3.1 近阀触发(F1) — 物体前沿在视野 y 方向跨过 realWidthMm × 此比例
    // 时立即派发触发,跳过等下一帧 miss 的开销。变速场景下自动适配:
    // 带速越快物体越早撞这条线,触发自然提前。
    //   0.4  = 视野上 40 % 处(默认,留更多余量给派发链路 + 物理阀执行延迟)
    //   < 0.4 触发更早,但类别置信度积累少,可能选错品类
    //   > 0.4 触发更晚,类别更稳,但留给链路的余量更小
    float   fireImminentImageYRatio = 0.4f;
    // PR-3.1 触发后黑名单滑动窗口长度(帧数)。在此窗口内同一物体的再次
    // 识别会被丢弃,防止 F1 触发后该物体还在视野里时产生"双喷"。
    //   2 帧(原默认): 软采样 2 帧/秒下覆盖 1 秒, 慢带 (≤ 30 m/min) 不够
    //                 因为物体留 FOV 时间 = (1270 − 508) / speed = 1524 ms
    //                 → 留出 524 ms 真空窗口, 易出现 ghost (0.30) 漏判后的双喷
    //  10 帧(新默认): softFps=2 下覆盖 5 秒, 覆盖到 5 m/min 也安全;
    //                 高速带物体早已离开 FOV, 加长窗口无实际负担 (ghost 池稳态
    //                 size 由密度 × 距离决定, 与覆盖时长无关; blacklist 多挂
    //                 几帧只是空跑时间检查, IoU 比对走 bbox 早退几乎零成本)
    bool    adaptiveBlacklist = false;
    int     blacklistMaxAgeMs = 30000;
    int     blacklistMaxEntries = 128;
    int     edgeTolerancePx = 10;
    int     recentFiredBlacklistFrames    = 10;
    // PR-3.1 黑名单命中阈值:max(IoU, coverage) ≥ 此值视为同物体。
    // 比跨帧关联 / 抑制池的 iouThreshold(0.30) 略松,提高带速估错时的容差。
    float   recentFiredBlacklistThreshold = 0.20f;

    // ---- belt & encoder ----
    // 标称皮带速度 (m/s,数值上等于 mm/ms)。语义:**启动期种子值** —
    //   - sessionStart 之后第一次有效 SpeedSample 到来前,Tracker /
    //     Dispatcher 用此值算 SortTask 时间表;
    //   - 一旦收到首个有效样本,该值就退场不再被使用(包括后续偶发的
    //     编码器失败 — last-good-value hold 由 onSpeedSample 保证);
    //   - 与 nominalSpeedMs 偏差超 valveSpeedRecalcPct 时,首个真实样本会
    //     触发一次整体重算,把暖机期用 nominal 派发的任务一次性纠正。
    // 注意:必须 > 0,否则 computePulses 全程返回空 → 静默不喷阀。
    float   nominalSpeedMs              = 0.5f;
    // 编码器 raw 语义(与 master 分支一致):raw 是板卡内部采样好的"瞬时转速代理",
    //   speed_m_per_min = raw * encoderRawToMPerMin
    //   speed_mm_per_ms = speed_m_per_min / 60        (m/s 与 mm/ms 数值相同)
    // 因此 raw 不是累计脉冲,也不是窗口增量脉冲,无需除以采样窗口或做差分。
    // 默认 0.5364:对齐离线仿真 K=0.00894 mm/ms·per_rpm(基于真实物体跨帧位移
    // 反推,与 log.txt 中"转速:Y r/min"== raw 等价)。master 历史硬编码 0.502
    // 与机器实测存在 ~6.85% 系统偏差,新值消除该偏差。
    float   encoderRawToMPerMin         = 0.5364f;
    int     encoderRequestIntervalMs    = 500;

    // ---- sorter ----
    enum class SorterMode { Valve, Arm };
    SorterMode sorterMode        = SorterMode::Valve;
    float      armDistanceMm     = 500.0f;
    // master caldistance.h::endToSpray=0.7m → 视野下游边到喷阀线 700 mm。
    float      valveDistanceMm   = 700.0f;

    // ---- valve ----
    int     valveTotalChannels   = 72;
    int     valveBoards          = 8;
    int     valveChannelsPerBoard = 9;
    float   valveXMinMm          = 0.0f;
    // master caldistance.h::step=realLength/72 表明阀阵列横跨整个视野 1520 mm,
    // 72 通道每个 ~21.11 mm。旧默认 560 让阀阵列只覆盖视野左下 ~37%。
    float   valveXMaxMm          = 1520.0f;
    // 与 dispatcher.cpp "单次触发" 语义配套:30% 那一行过阀线时打一组 pulse,
    // 之后物体后段 mask 不再扫描。每物体最多产生 1 组(可能跨多块阀板)pulse。
    float   valveHeadSkipRatio   = 0.30f;
    int     valveOpenDurationMs  = 50;
    int     valveMinCmdIntervalMs = 50;
    int     valveSpeedRecalcPct  = 20;
    int     dTime = 0;

    // ---- arm stub (本期仅日志) ----
    float   armAOriginXMm = 0.0f;
    float   armAOriginYMm = 0.0f;
    int     armAXSign     = 1;
    int     armAYSign     = 1;
    float   armBOriginXMm = 0.0f;
    float   armBOriginYMm = 0.0f;
    int     armBXSign     = 1;
    int     armBYSign     = 1;

    // ---- persistence ----
    bool    saveRaw           = false;
    float   rawSampleRatio    = 0.1f;
    bool    saveResult        = false;
    QString saveDir           = "/data/captures";
    QString armStubCsv        = "/data/logs/arm_stub.csv";

    // ---- 运行期 session 选项(从 UI 合成) ----
    // 前端"品类"按钮勾选集合对应的 class_id
    QSet<int> enabledClassIds;
};

// 从 config.ini 加载一份配置(复用 QSettings)。
// path 为 ini 文件路径,传空时使用 "config.ini"(工作目录)。
RuntimeConfig loadRuntimeConfig(const QString& iniPath = QString());

Q_DECLARE_METATYPE(RuntimeConfig)

#endif // RUNTIME_CONFIG_H
