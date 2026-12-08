// 必须**先**把会被 dispatcher.h 间接拉入的标准库 / OpenCV 头先 include 一次,
// 让其中 private / protected 修饰符正常解析、固化访问控制。否则下面
// `#define private public` 会污染 std::stringstream 等的内部 private 字段,
// gcc 报 "redeclared with different access"。
#include <QtTest/QtTest>
#include <QSignalSpy>
#include "pipeline/pipeline_clock.h"
#include <QTemporaryDir>
#include <QFile>
#include <opencv2/core.hpp>

#define private public
#define protected public
#include "pipeline/dispatcher.h"
#undef private
#undef protected

namespace {

RuntimeConfig makeValveCfg(const QString& csv = QString())
{
    RuntimeConfig c;
    c.sorterMode            = RuntimeConfig::SorterMode::Valve;
    c.realWidthMm           = 480.0f;
    c.valveDistanceMm       = 100.0f;   // valve line yb = 580 mm
    c.maskRasterMmPerPx     = 2.0f;
    c.valveTotalChannels    = 72;
    c.valveBoards           = 8;
    c.valveChannelsPerBoard = 9;
    c.valveXMinMm           = 0.0f;
    c.valveXMaxMm           = 720.0f;   // 每通道 10 mm
    c.valveHeadSkipRatio    = 0.0f;
    c.valveOpenDurationMs   = 10;
    c.valveMinCmdIntervalMs = 10;
    c.valveSpeedRecalcPct   = 20;
    c.nominalSpeedMs        = 0.5f;     // mm/ms = m/s, fallback
    c.armStubCsv            = csv;
    return c;
}

RuntimeConfig makeArmCfg(const QString& csv)
{
    RuntimeConfig c = makeValveCfg(csv);
    c.sorterMode = RuntimeConfig::SorterMode::Arm;
    return c;
}

// 构造一个"全 1"的 mask 作 SortTask.maskBeltRaster。
// bbox 以"belt raster px"为单位(mm_per_px = 2.0),mask 大小 = bbox.size()。
SortTask makeTask(int trackId, int classId,
                  int bx_raster, int by_raster, int bw_raster, int bh_raster,
                  qint64 tCaptureMs,
                  float speedMmPerMs = 0.5f)
{
    SortTask t;
    t.trackId             = trackId;
    t.finalClassId        = classId;
    t.tCaptureMs          = tCaptureMs;
    t.bboxBeltRasterPx    = cv::Rect(bx_raster, by_raster, bw_raster, bh_raster);
    t.maskBeltRaster      = cv::Mat(bh_raster, bw_raster, CV_8UC1, cv::Scalar(1));
    t.currentSpeedMmPerMs = speedMmPerMs;
    return t;
}

}  // namespace

static void feedTask(Dispatcher& worker, const SortTask& value)
{
    worker.onSortTask(value, value.tCaptureMs);
}

class DispatcherTest : public QObject
{
    Q_OBJECT
private slots:
    void valveMode_emitsEnqueuePulses_forReachableObject();
    void valveMode_returnsEmpty_whenObjectAlreadyPastValveLine();
    void valveMode_cancelPulses_onSessionStop();
    void armMode_writesCsvAndEmitsArmStubDispatched();
    void speedSample_triggersRecomputation_whenChangeExceedsThreshold();
    void speedSample_noRecomputation_whenChangeWithinThreshold();

    // B5
    void speedSample_firstValidSampleFarFromNominal_triggersRecomputation();
    void speedSample_firstValidSampleCloseToNominal_noRecomputation();

    // B6
    void speedSample_slowDriftAccumulating_triggersOnceCumulativeExceedsThreshold();
    void speedSample_slowDriftRebaselinedAfterRecompute();

    // 单次触发 + head_skip=30% 语义
    void valveMode_singlePulseOnly_forLargeObject();
    void valveMode_headSkipRatio30_offsetsTOpenStartCorrectly();

    // 现场调参热更新 setter
    void onSetValveDistanceMm_updatesAndClamps();

    // B1 / B2 last-good-value hold:无效样本不污染 m_lastSpeed 与基线
    void speedSample_invalidSample_doesNotResetLastSpeed();
    void speedSample_invalidSample_doesNotResetRecomputeBaseline();
    void speedSample_invalidThenValid_doesNotRetriggerFirstValidNominalCheck();

    // B3 m_pending 主路径释放(方案 B)+ 时间兜底(方案 A)
    void onPulsesCompleted_removesEntryFromPending();
    void onPulsesCompleted_unknownTrackId_isNoop();
    void purgeStaleEntries_removesExpiredEntries_basedOnTailTime();
    void purgeStaleEntries_keepsInFlightEntries();
    void purgeStaleEntries_hardCap_whenSpeedUnknown();
};

void DispatcherTest::valveMode_emitsEnqueuePulses_forReachableObject()
{
    Dispatcher dsp;
    const RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    // valve line yb = 580 mm; 设一个 bbox.y = 50 raster => 100 mm (yb),远未到阀线。
    // bbox 宽度 5 raster = 10 mm,刚好覆盖第 0 条通道。
    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    QSignalSpy warn(&dsp, &Dispatcher::warning);

    const SortTask task = makeTask(1, 3, /*bx*/0, /*by*/50, /*bw*/5, /*bh*/5,
                                   /*tCaptureMs*/1000, /*speed*/0.5f);
    feedTask(dsp, task);

    QCOMPARE(enq.count(), 1);
    QCOMPARE(warn.count(), 0);

    const QVector<ValvePulse> pulses = enq.takeFirst().at(0).value<QVector<ValvePulse>>();
    QVERIFY(!pulses.isEmpty());
    QCOMPARE(static_cast<int>(pulses.front().boardId), 1);   // 第 0 通道 -> board 1
    QVERIFY(pulses.front().channelMask & 0x0001u);           // bit0
    // tOpen 应落在 tCapture 之后(物体到阀线才开),tClose > tOpen。
    QVERIFY(pulses.front().tOpenMs >= task.tCaptureMs);
    QVERIFY(pulses.front().tCloseMs > pulses.front().tOpenMs);
}

void DispatcherTest::valveMode_returnsEmpty_whenObjectAlreadyPastValveLine()
{
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    // 把 bbox.y 放到远超 valveLine 的位置:bbox.y = 400 raster => 800 mm > 580 mm。
    // mask 的后沿更在后方,computePulses 判定 dy_tail<0,返回空。
    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    QSignalSpy warn(&dsp, &Dispatcher::warning);

    const SortTask task = makeTask(2, 1, 0, 400, 5, 5, 1000, 0.5f);
    feedTask(dsp, task);

    QCOMPARE(enq.count(), 0);
    QCOMPARE(warn.count(), 1);              // 空脉冲 -> 发告警
    QCOMPARE(dsp.m_pending.size(), 0);      // 空脉冲不进 pending
}

void DispatcherTest::valveMode_cancelPulses_onSessionStop()
{
    Dispatcher dsp;
    const RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    feedTask(dsp, makeTask(10, 3, 0, 50, 5, 5, 1000, 0.5f));
    feedTask(dsp, makeTask(11, 3, 0, 60, 5, 5, 1000, 0.5f));
    QCOMPARE(enq.count(), 2);

    dsp.onSessionStop();
    QCOMPARE(cancel.count(), 2);            // 两个 pending 都被 cancel
    QCOMPARE(dsp.m_pending.size(), 0);
    QCOMPARE(dsp.m_sessionActive, false);
}

void DispatcherTest::armMode_writesCsvAndEmitsArmStubDispatched()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString csv = dir.path() + "/arm.csv";

    Dispatcher dsp;
    RuntimeConfig cfg = makeArmCfg(csv);
    cfg.armAOriginXMm = 0.0f;
    cfg.armAOriginYMm = 0.0f;
    cfg.armAXSign     = 1;
    cfg.armAYSign     = 1;
    dsp.onSessionStart(cfg);

    QSignalSpy emitted(&dsp, &Dispatcher::armStubDispatched);

    // bbox 中心: (bx + bw/2) * mm_per_px = (10+5)*2 = 30mm;(by + bh/2)*2 = (20+5)*2 = 50mm
    feedTask(dsp, makeTask(5, 7, 10, 20, 10, 10, /*tCapture*/1000, 0.5f));
    QCOMPARE(emitted.count(), 1);
    const auto args = emitted.takeFirst();
    QCOMPARE(args.at(0).toInt(), 5);   // trackId
    QCOMPARE(args.at(1).toInt(), 7);   // classId
    QCOMPARE(args.at(2).toFloat(), 30.0f);  // armA_x
    QCOMPARE(args.at(3).toFloat(), 50.0f);  // armA_y

    // 文件必然已经创建、含表头 + 一行。
    // 注意:Dispatcher::openArmCsv 实际把 CSV 落在 <csvDir>/yyyyMMdd/<file> 子目
    // 录里(commit 910d4d4 引入按日期切分目录),不是 cfg.armStubCsv 直给的路径。
    dsp.onSessionStop();  // flush + close
    const QFileInfo csvInfo(csv);
    const QString today    = QDate::currentDate().toString("yyyyMMdd");
    const QString actualPath = QDir(csvInfo.dir().filePath(today))
                                   .filePath(csvInfo.fileName());
    QFile f(actualPath);
    QVERIFY2(f.exists(), qPrintable(QStringLiteral("expected %1 to exist").arg(actualPath)));
    QVERIFY(f.open(QIODevice::ReadOnly | QIODevice::Text));
    const QByteArray body = f.readAll();
    QVERIFY(body.startsWith("ts_iso,trackId,classId,cx_mm,cy_mm,armA_x,armA_y,armB_x,armB_y"));
    QVERIFY(body.contains(",5,7,"));   // trackId/classId 正确写入
}

void DispatcherTest::speedSample_triggersRecomputation_whenChangeExceedsThreshold()
{
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.valveSpeedRecalcPct = 20;   // 20%
    dsp.onSessionStart(cfg);

    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    // 先产生一个 pending task:onSortTask 使用 lastSpeed.valid=false 走 cfg.nominalSpeedMs=0.5
    feedTask(dsp, makeTask(42, 3, 0, 50, 5, 5, 1000, 0.5f));
    QCOMPARE(enq.count(), 1);

    // 第一次速度样本:设定 baseline = 0.5
    SpeedSample s;
    s.valid = true; s.tMs = 1200; s.speedMmPerMs = 0.5f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);   // 与 baseline 一致,不触发

    // 第二次速度样本:0.7 vs 0.5 = 40% 偏差,超过 20% -> 重算
    s.tMs = 1400; s.speedMmPerMs = 0.7f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 1);
    QCOMPARE(enq.count(), 2);
}

void DispatcherTest::speedSample_noRecomputation_whenChangeWithinThreshold()
{
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    feedTask(dsp, makeTask(42, 3, 0, 50, 5, 5, 1000, 0.5f));

    SpeedSample s; s.valid = true; s.tMs = 1200; s.speedMmPerMs = 0.5f;
    dsp.onSpeedSample(s);
    s.tMs = 1400; s.speedMmPerMs = 0.55f;    // 10%,低于 20%
    dsp.onSpeedSample(s);

    QCOMPARE(cancel.count(), 0);
}

// --- B5 启动首个有效速度与 nominal 偏差超阈应触发重算 -----------------------

void DispatcherTest::speedSample_firstValidSampleFarFromNominal_triggersRecomputation()
{
    // 启动后 SortTask 走 m_lastSpeed.valid=false 用 cfg.nominalSpeedMs 派发。
    // 首个有效速度若与 nominal 偏差 > 阈值,应一次性重算所有 pending,把"暖
    // 机偏差"修正掉。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    // 没有 SpeedSample,任务用 nominal=0.5 派发
    feedTask(dsp, makeTask(42, 3, 0, 50, 5, 5, 1000, 0.5f));
    QCOMPARE(enq.count(), 1);

    // 首个有效速度 0.3 与 nominal 0.5 偏差 = 40% > 20% → 强制重算
    SpeedSample s;
    s.valid = true; s.tMs = 1100; s.speedMmPerMs = 0.3f;
    dsp.onSpeedSample(s);

    QCOMPARE(cancel.count(), 1);
    QCOMPARE(enq.count(), 2);
}

void DispatcherTest::speedSample_firstValidSampleCloseToNominal_noRecomputation()
{
    // 首个有效速度与 nominal 接近(< 阈值),不触发重算 — 避免无意义的
    // cancel/enqueue 风暴。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    feedTask(dsp, makeTask(42, 3, 0, 50, 5, 5, 1000, 0.5f));

    SpeedSample s;
    s.valid = true; s.tMs = 1100; s.speedMmPerMs = 0.55f;  // 与 nominal 偏 10%
    dsp.onSpeedSample(s);

    QCOMPARE(cancel.count(), 0);
}

// --- B6 慢漂移基线化:累计漂移而非相邻样本对比 ----------------------------

void DispatcherTest::speedSample_slowDriftAccumulating_triggersOnceCumulativeExceedsThreshold()
{
    // 慢漂移场景:每步增 ~6%,相邻偏差 < 20% 阈值;
    // 但与"初始基线"的累计偏差跨过 20% 时应触发一次重算。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    feedTask(dsp, makeTask(42, 3, 0, 50, 5, 5, 1000, 0.5f));
    QCOMPARE(enq.count(), 1);

    // 首速 0.5 与 nominal 一致 → 不触发;基线初始化为 0.5
    SpeedSample s;
    s.valid = true; s.tMs = 1100; s.speedMmPerMs = 0.5f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);

    // 步进:相邻偏差始终 < 20%,但与 baseline 0.5 比逐步累积
    s.tMs = 1200; s.speedMmPerMs = 0.53f;   // vs 0.5 = 6% → 不触发
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);

    s.tMs = 1300; s.speedMmPerMs = 0.56f;   // vs 0.5 = 12% → 不触发
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);

    s.tMs = 1400; s.speedMmPerMs = 0.59f;   // vs 0.5 = 18% → 不触发
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);

    s.tMs = 1500; s.speedMmPerMs = 0.62f;   // vs 0.5 = 24% → 触发,基线重置为 0.62
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 1);
    QCOMPARE(enq.count(), 2);
}

void DispatcherTest::speedSample_slowDriftRebaselinedAfterRecompute()
{
    // 重算后 baseline 应被刷新到当前样本,后续小步漂移以新 baseline 为基准
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    feedTask(dsp, makeTask(42, 3, 0, 50, 5, 5, 1000, 0.5f));

    // 把 baseline 推到 0.7
    SpeedSample s;
    s.valid = true; s.tMs = 1100; s.speedMmPerMs = 0.5f;
    dsp.onSpeedSample(s);   // baseline=0.5
    s.tMs = 1200; s.speedMmPerMs = 0.7f;   // vs 0.5 = 40% → 触发,baseline 刷为 0.7
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 1);

    // 之后小步漂移以新 baseline 0.7 为基准:0.78 vs 0.7 = 11% < 20% → 不触发
    s.tMs = 1300; s.speedMmPerMs = 0.78f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 1);

    // 0.85 vs 0.7 = 21% → 触发
    s.tMs = 1400; s.speedMmPerMs = 0.85f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 2);
}

// --- 单次触发 + head_skip=30% 语义 ----------------------------------------

void DispatcherTest::valveMode_singlePulseOnly_forLargeObject()
{
    // 旧"滚动投影"会从 row_open_start 一直扫到 mask 后沿,
    // 在 valveOpenDurationMs=10ms 步长下对一个 200mm 长的物体可产生 ~28 组
    // pulse;新逻辑(emittedOnce)必须只生成 1 组,即使 mask 很长。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.valveHeadSkipRatio  = 0.30f;
    cfg.valveOpenDurationMs = 10;
    dsp.onSessionStart(cfg);

    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);

    // bbox: y=50 raster (yb_min=100mm), h=100 raster (yb_max=300mm) → 长 200mm。
    // valveLine yb = realWidth + valveDistance = 480+100 = 580mm,远未到达。
    const SortTask task = makeTask(101, 3, /*bx*/0, /*by*/50, /*bw*/5, /*bh*/100,
                                   /*tCapture*/1000, /*speed*/0.5f);
    feedTask(dsp, task);

    QCOMPARE(enq.count(), 1);
    const QVector<ValvePulse> pulses = enq.takeFirst().at(0).value<QVector<ValvePulse>>();
    QCOMPARE(pulses.size(), 1);   // 单次触发:即使物体长,也只有 1 个 pulse
    QCOMPARE(pulses.front().tCloseMs - pulses.front().tOpenMs,
             qint64(cfg.valveOpenDurationMs));   // pulse 持续 valveOpenDurationMs=10ms

    // tOpen 对应 row_open_start:totalArea=500,skipArea=150,每行 5 像素,
    // 从 r=99 累计到 r=70 时累计 150 → row_open_start=70。
    // yb_open = (50+70)*2 = 240mm, dy_open = 580-240 = 340mm,
    // tOpen = 1000 + 340/0.5 = 1680ms。
    QCOMPARE(pulses.front().tOpenMs, qint64(1680));
}

void DispatcherTest::valveMode_headSkipRatio30_offsetsTOpenStartCorrectly()
{
    // 同一物体在 head_skip=0 vs head_skip=0.30 下,
    // tOpen 应该被 30% 的"前沿留白"推迟一段时间。
    // 物体高 100 raster (200mm),30% 留白 = 60mm 的前段不喷,
    // 但 row 是按"非零像素累计"算的:全 1 mask 下每行 5 像素,
    // skipArea=150 时 row_open_start 从 99 推到 70 (差 29 行 × 2mm = 58mm),
    // 时间差 = 58/0.5 = 116ms。
    Dispatcher dsp0;
    RuntimeConfig cfg = makeValveCfg();
    cfg.valveOpenDurationMs = 10;
    cfg.valveHeadSkipRatio  = 0.0f;
    dsp0.onSessionStart(cfg);
    QSignalSpy enq0(&dsp0, &Dispatcher::enqueuePulses);
    feedTask(dsp0, makeTask(201, 3, 0, 50, 5, 100, 1000, 0.5f));
    QCOMPARE(enq0.count(), 1);
    const qint64 tOpen0 =
        enq0.takeFirst().at(0).value<QVector<ValvePulse>>().front().tOpenMs;

    Dispatcher dsp30;
    cfg.valveHeadSkipRatio = 0.30f;
    dsp30.onSessionStart(cfg);
    QSignalSpy enq30(&dsp30, &Dispatcher::enqueuePulses);
    feedTask(dsp30, makeTask(202, 3, 0, 50, 5, 100, 1000, 0.5f));
    QCOMPARE(enq30.count(), 1);
    const qint64 tOpen30 =
        enq30.takeFirst().at(0).value<QVector<ValvePulse>>().front().tOpenMs;

    QVERIFY2(tOpen30 > tOpen0, "head_skip=0.30 应让 tOpen 推迟于 head_skip=0");
    QCOMPARE(tOpen30 - tOpen0, qint64(116));   // 见上注释推导
}

// =============================================================================
// 现场调参 setter — clamp 行为
// =============================================================================

void DispatcherTest::onSetValveDistanceMm_updatesAndClamps()
{
    Dispatcher d;
    RuntimeConfig cfg = makeValveCfg();
    d.onSessionStart(cfg);

    d.onSetValveDistanceMm(900.0f);
    QCOMPARE(d.m_cfg.valveDistanceMm, 900.0f);

    d.onSetValveDistanceMm(10000.0f);                      // 超上限
    QCOMPARE(d.m_cfg.valveDistanceMm, 5000.0f);

    d.onSetValveDistanceMm(10.0f);                         // 超下限
    QCOMPARE(d.m_cfg.valveDistanceMm, 50.0f);
}

// =============================================================================
// B1 / B2 last-good-value hold 回归
// =============================================================================

void DispatcherTest::speedSample_invalidSample_doesNotResetLastSpeed()
{
    // B1:编码器偶发失败 emit invalid SpeedSample 不能擦掉 m_lastSpeed。
    // 否则后续 SortTask 在 task.currentSpeedMmPerMs 也无效时会回退到 nominal,
    // 喷阀时刻偏几百毫秒。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    // 灌一次真实速度 0.7
    SpeedSample s;
    s.valid = true; s.tMs = 100; s.speedMmPerMs = 0.7f;
    dsp.onSpeedSample(s);
    QCOMPARE(dsp.m_lastSpeed.valid, true);
    QCOMPARE(dsp.m_lastSpeed.speedMmPerMs, 0.7f);

    // 模拟串口短帧 / 超时:invalid 样本进来,m_lastSpeed 不应被擦掉
    SpeedSample bad;
    bad.valid = false; bad.tMs = 200; bad.speedMmPerMs = 0.0f;
    dsp.onSpeedSample(bad);
    QCOMPARE(dsp.m_lastSpeed.valid, true);
    QCOMPARE(dsp.m_lastSpeed.speedMmPerMs, 0.7f);

    // 此时 task.currentSpeedMmPerMs=0(无效) 的 SortTask 应回退到
    // m_lastSpeed=0.7,而不是 nominal=0.5。
    SortTask task = makeTask(1, 3, 0, 50, 5, 5, 1000, 0.0f);
    task.currentSpeedMmPerMs = 0.0f;
    QSignalSpy enq(&dsp, &Dispatcher::enqueuePulses);
    feedTask(dsp, task);
    QCOMPARE(enq.count(), 1);
    const ValvePulse p = enq.takeFirst().at(0).value<QVector<ValvePulse>>().front();
    // valveLineYb = 580 mm,bbox.y=50 raster→100 mm yb_min,bbox 高 5 raster→10 mm
    // bbox_yb_max=110, dy_head=470,head_skip=0 → tOpen = 1000 + 470/0.7 ≈ 1671
    QVERIFY2(p.tOpenMs > qint64(1650) && p.tOpenMs < qint64(1690),
             qPrintable(QStringLiteral("expected ~1671 (last-good 0.7), got %1 — "
                                       "若退化到 nominal 0.5 应是 ~1940")
                            .arg(p.tOpenMs)));
}

void DispatcherTest::speedSample_invalidSample_doesNotResetRecomputeBaseline()
{
    // B2:invalid 样本不能让 m_recomputeBaseSpeed 失效;否则下一个有效
    // 样本会被当作 "firstValid" 与 nominal 比,基线被重置,慢漂移累计
    // 检测被吞掉。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    // 先把基线置成 0.5(首样本 = nominal,不触发)
    SpeedSample s; s.valid = true; s.tMs = 100; s.speedMmPerMs = 0.5f;
    dsp.onSpeedSample(s);
    QCOMPARE(dsp.m_recomputeBaseSpeed.valid, true);
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.5f);

    // 慢漂:0.55(10%,不触发);基线仍是 0.5
    s.tMs = 200; s.speedMmPerMs = 0.55f;
    dsp.onSpeedSample(s);
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.5f);

    // 编码器临时失败 → invalid。基线必须保留为 0.5,不能跟着 invalid 飘。
    SpeedSample bad; bad.valid = false; bad.tMs = 300; bad.speedMmPerMs = 0.0f;
    dsp.onSpeedSample(bad);
    QCOMPARE(dsp.m_recomputeBaseSpeed.valid, true);
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.5f);

    // 再灌一个 0.58(相对 baseline 0.5 = 16%,不触发);
    // 旧 bug 下:invalid 让 m_lastSpeed.valid=false → 这里被当成 firstValid,
    //          baseline 重置成 0.58、且与 nominal 0.5 比 16% < 20% 不触发,
    //          但**慢漂积累的 16% 信息已经丢了**。
    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);
    s.tMs = 400; s.speedMmPerMs = 0.58f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.5f);  // 基线保持

    // 0.62:相对真实 baseline 0.5 = 24% 跨过 20% 阈值 → 必须触发。
    s.tMs = 500; s.speedMmPerMs = 0.62f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);                  // 没 pending,cancel 不会发
    // 触发后基线刷为 0.62
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.62f);
}

void DispatcherTest::speedSample_invalidThenValid_doesNotRetriggerFirstValidNominalCheck()
{
    // "firstValid" 只在 sessionStart 之后第一个有效样本时生效。任何 invalid
    // 之后的下一次有效样本都应该走 baseline 路径,不能重新跑 vs-nominal 比对。
    //
    // 旧 bug:invalid 让 m_lastSpeed.valid=false → 下一次 valid 被当作
    //   firstValid → m_recomputeBaseSpeed 被重置成最新值。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs      = 0.5f;
    cfg.valveSpeedRecalcPct = 20;
    dsp.onSessionStart(cfg);

    QSignalSpy cancel(&dsp, &Dispatcher::cancelPulses);

    // 首样本 0.5(= nominal),基线置 0.5。
    SpeedSample s; s.valid = true; s.tMs = 100; s.speedMmPerMs = 0.5f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.5f);

    // invalid。
    SpeedSample bad; bad.valid = false; bad.tMs = 200;
    dsp.onSpeedSample(bad);

    // 选一个对 nominal、对 baseline 都不会触发的值(0.55):验证
    // baseline 没有被这次 valid 重置成 0.55。
    s.tMs = 300; s.speedMmPerMs = 0.55f;
    dsp.onSpeedSample(s);
    QCOMPARE(cancel.count(), 0);
    QCOMPARE(dsp.m_recomputeBaseSpeed.valid, true);
    QCOMPARE(dsp.m_recomputeBaseSpeed.speedMmPerMs, 0.5f);
}

// =============================================================================
// B3 m_pending 释放路径
//   主路径(方案 B):BoardWorker::pulsesCompleted(trackId) → onPulsesCompleted
//   兜底  (方案 A):purgeStaleEntries 按"在队中时长 vs 估算飞行 + 余量"老化
// =============================================================================

void DispatcherTest::onPulsesCompleted_removesEntryFromPending()
{
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    feedTask(dsp, makeTask(10, 3, 0, 50, 5, 5, 1000, 0.5f));
    feedTask(dsp, makeTask(11, 3, 0, 60, 5, 5, 1000, 0.5f));
    QCOMPARE(dsp.m_pending.size(), 2);

    dsp.onPulsesCompleted(10);
    QCOMPARE(dsp.m_pending.size(), 1);
    QVERIFY(!dsp.m_pending.contains(10));
    QVERIFY( dsp.m_pending.contains(11));

    dsp.onPulsesCompleted(11);
    QCOMPARE(dsp.m_pending.size(), 0);
}

void DispatcherTest::onPulsesCompleted_unknownTrackId_isNoop()
{
    // 幂等:trackId 不存在时不应改动其它条目(可能刚被 onSpeedSample 重算后
    // drop 或刚被 purgeStaleEntries 清掉)。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    feedTask(dsp, makeTask(10, 3, 0, 50, 5, 5, 1000, 0.5f));
    QCOMPARE(dsp.m_pending.size(), 1);

    dsp.onPulsesCompleted(999);
    QCOMPARE(dsp.m_pending.size(), 1);
    QVERIFY(dsp.m_pending.contains(10));
}

void DispatcherTest::purgeStaleEntries_removesExpiredEntries_basedOnTailTime()
{
    // bbox.y=50 raster → bbox_yb_min=100 mm,valveLineYb=580 → dy_tail=480
    // speed=0.5 → 估算飞行 960 ms,safety=1000 ms → 阈值 1960 ms。
    // 把 enqueuedAtMs 设到 pipeline::nowMs() - 10s,elapsed=10000 > 1960 → 清。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    Dispatcher::PendingEntry e;
    e.task          = makeTask(42, 3, 0, 50, 5, 5, /*tCap*/1000, /*v*/0.5f);
    e.enqueuedAtMs  = pipeline::nowMs() - 10'000;
    dsp.m_pending.insert(42, e);

    dsp.purgeStaleEntries();
    QVERIFY(!dsp.m_pending.contains(42));
}

void DispatcherTest::purgeStaleEntries_keepsInFlightEntries()
{
    // 同一任务,但刚入队 → elapsed≈0,远小于阈值 → 必须保留。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    dsp.onSessionStart(cfg);

    Dispatcher::PendingEntry e;
    e.task          = makeTask(42, 3, 0, 50, 5, 5, /*tCap*/1000, /*v*/0.5f);
    e.enqueuedAtMs  = pipeline::nowMs();
    dsp.m_pending.insert(42, e);

    dsp.purgeStaleEntries();
    QVERIFY(dsp.m_pending.contains(42));
}

void DispatcherTest::purgeStaleEntries_hardCap_whenSpeedUnknown()
{
    // task.speed=0、m_lastSpeed.valid=false、nominal=0 → 估算返回 LLONG_MAX,
    // 走硬上限 kPurgeHardCapMs(5 min)。
    Dispatcher dsp;
    RuntimeConfig cfg = makeValveCfg();
    cfg.nominalSpeedMs = 0.0f;
    dsp.onSessionStart(cfg);

    // 6 分钟前的条目:elapsed > 5 min → 清
    Dispatcher::PendingEntry oldEntry;
    oldEntry.task          = makeTask(42, 3, 0, 50, 5, 5, /*tCap*/1000, /*v*/0.0f);
    oldEntry.task.currentSpeedMmPerMs = 0.0f;
    oldEntry.enqueuedAtMs  = pipeline::nowMs() - 360'000;
    dsp.m_pending.insert(42, oldEntry);

    // 30 秒前的条目:elapsed < 5 min → 保留(硬上限保护下限)
    Dispatcher::PendingEntry freshEntry;
    freshEntry.task          = makeTask(43, 3, 0, 50, 5, 5, /*tCap*/1000, /*v*/0.0f);
    freshEntry.task.currentSpeedMmPerMs = 0.0f;
    freshEntry.enqueuedAtMs  = pipeline::nowMs() - 30'000;
    dsp.m_pending.insert(43, freshEntry);

    dsp.purgeStaleEntries();
    QVERIFY(!dsp.m_pending.contains(42));
    QVERIFY( dsp.m_pending.contains(43));
}

QObject* makeDispatcherTest() { return new DispatcherTest; }

#include "test_dispatcher.moc"
