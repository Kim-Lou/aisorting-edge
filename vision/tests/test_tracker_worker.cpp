// 测试 TrackerWorker 关键路径:首帧丢弃、IoU 关联、触发、已分拣池抑制。
// 为了直接调 private 方法/访问 private 成员,这里局部宏改访问控制。
// 仅此 TU 生效,不影响生产代码。
//
// 必须**先**把会被 tracker_worker.h 间接拉入的标准库 / OpenCV 头先 include
// 一次,让其中 private / protected 修饰符正常解析、固化访问控制。否则下面
// `#define private public` 会污染 std::stringstream 等的内部 private 字段,
// gcc 报 "redeclared with different access"(参见 test_dispatcher.cpp 同样
// 修复)。
#include <QtTest/QtTest>
#include <QSignalSpy>
#include <opencv2/imgproc.hpp>

#define private public
#define protected public
#include "pipeline/tracker_worker.h"
#undef private
#undef protected

#include "pipeline/pipeline_clock.h"

namespace {

RuntimeConfig makeCfg()
{
    RuntimeConfig c;
    c.realLengthMm          = 640.0f;
    c.realWidthMm           = 480.0f;
    c.maskRasterMmPerPx     = 2.0f;
    c.iouThreshold          = 0.3f;
    c.missFramesX           = 2;
    c.updateFramesY         = 2;   // 小 Y,便于用 2 帧即可触发
    c.dispatchedPoolClearMm = 100.0f;
    c.valveDistanceMm       = 50.0f;
    c.nominalSpeedMs        = 0.0f;  // 不想让物体在 belt 上滑,除非单独设置 lastSpeed
    return c;
}

// 构造一个像素空间上的 DetectedObject:bbox + 全 1 mask
DetectedObject makeDet(int classId, float conf,
                       int x, int y, int w, int h)
{
    DetectedObject d;
    d.classId    = classId;
    d.confidence = conf;
    d.bboxPx     = cv::Rect(x, y, w, h);
    d.maskPx     = cv::Mat(h, w, CV_8UC1, cv::Scalar(1));
    d.centerPx   = cv::Point2f(x + w * 0.5f, y + h * 0.5f);
    return d;
}

DetectedFrame makeFrame(qint64 tCapture,
                        int imgW, int imgH,
                        std::initializer_list<DetectedObject> dets)
{
    DetectedFrame f;
    f.tCaptureMs   = tCapture;
    f.tInferDoneMs = tCapture + 1;
    f.imgWidthPx   = imgW;
    f.imgHeightPx  = imgH;
    for (const auto& d : dets) f.objs.push_back(d);
    return f;
}

}  // namespace

static void feedFrame(TrackerWorker& worker, const DetectedFrame& value)
{
    worker.onFrameInferred(value, QString(), value.tCaptureMs);
}

class TrackerWorkerTest : public QObject
{
    Q_OBJECT
private slots:
    void firstFrame_registersAllAsGhosts();
    void newDet_createsActiveTrack();
    void firstFrame_lingeringObjectIsSuppressedNextFrame();
    void repeatedDet_increasesUpdateCountAndTriggersSortTask_whenClassEnabled();
    void repeatedDet_doesNotTrigger_whenClassDisabled();
    void missCount_reachesThresholdAndTriggers_ifUpdateAlreadyEnough();
    void ghostSuppression_preventsResortOfSameObject();
    void ghostSuppression_hit_updatesGhostByMaskUnion();
    void associatedDet_mergesMaskWithHistoricalTrack();
    void maskIoU_zeroOnDisjointBboxes();
    void maskIoU_oneOnIdentical();
    void maskCoverage_zeroOnDisjointBboxes();
    void maskCoverage_oneWhenAIsSubsetOfB();
    void rasterizeToBelt_scalesPixelToMmCorrectly();
    // R1 (§3.6):"残->全"场景下,IoU 低但 coverage 高,
    // 应被合并到同一 trackId,而非误新建第二条 track。
    void partialDet_mergesIntoFullTrack_viaCoverage();
    void partialDet_hitsGhostPool_viaCoverage();

    // R2 (§3.7):frameAnnotationReady 信号 —— 每帧无条件 emit,
    // bindings 与 frame.objs 一一对应,字段语义如 DetTrackBinding 所述。
    void r2_firstFrame_emitsBindingsWithFirstFrameGhostFlag();
    void r2_normalFrame_emptyDets_stillEmitsEmptyBindings();
    void r2_normalFrame_newAndAssociatedAndGhost_setsCorrectFields();

    // PR-3.1: F1 近阀触发 + 短窗口黑名单
    void f1_triggersWhenLeadingEdgeAtImageMidline();
    void f1_doesNotTriggerWhenLeadingEdgeAboveMidline();
    void f1_extrapolatesAcrossMidlineUnderSpeed();
    void f1_triggeredTrackEntersBlacklist();
    void f1_doesNotTriggerWhenRatioSetHigh();
    void blacklist_suppressesNextFrameDetectionOfSameObject();
    void blacklist_entryRollsForwardWithNewObservation();
    void blacklist_expiresAfterConfiguredFrames();
    void adaptiveBlacklistUsesCaptureTime();
    void blacklist_catchesDetMissedByGhostThreshold();

    // 现场调参热更新 setter
    void onSetFireImminentImageYRatio_updatesAndClamps();
    void onSetValveDistanceMm_updatesAndClamps();

    // ✦ B1 last-good-value hold:无效样本不污染 m_lastSpeed
    void speedSample_invalidSample_doesNotResetLastSpeed();
};

void TrackerWorkerTest::firstFrame_registersAllAsGhosts()
{
    // AC15 重定义:启动首帧里已经在视野的物体不能形成 track、不能触发分拣,
    // 但必须作为 ghost 抑制同一物体在后续帧再次被识别。
    TrackerWorker trk;
    trk.onSessionStart(makeCfg());
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    DetectedFrame f = makeFrame(100, 640, 480, {makeDet(1, 0.9f, 10, 10, 40, 40)});
    feedFrame(trk, f);

    QCOMPARE(trk.m_active.size(), 0);          // 首帧不入 active
    QCOMPARE(trk.m_ghosts.size(), 1);          // 首帧全进 ghost
    QCOMPARE(trk.m_firstFrame, false);
    QCOMPARE(spy.count(), 0);                  // 未触发分拣
}

void TrackerWorkerTest::firstFrame_lingeringObjectIsSuppressedNextFrame()
{
    // 首帧有一个物体 A,下一帧它还在视野同一位置,应被 ghost 抑制,
    // 不会新建 track,也不会触发 SortTask。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.updateFramesY = 2;
    // valveLineYb = realWidthMm + valveDistanceMm = 480 + 50 = 530 mm;
    // ghost bbox.y = 10 raster => 20 mm。nominalSpeed=0,ghost 不会被 purge。
    cfg.dispatchedPoolClearMm = 10000.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));  // 首帧入 ghost

    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));  // 同位置 det,应被抑制
    QCOMPARE(trk.m_active.size(), 0);
    QCOMPARE(spy.count(), 0);
}

void TrackerWorkerTest::newDet_createsActiveTrack()
{
    TrackerWorker trk;
    trk.onSessionStart(makeCfg());
    // 先消费一个首帧(任意 det,会被丢弃),让后续帧开始正常处理
    feedFrame(trk, makeFrame(100, 640, 480, {}));

    DetectedFrame f = makeFrame(200, 640, 480, {makeDet(1, 0.9f, 10, 10, 40, 40)});
    feedFrame(trk, f);
    QCOMPARE(trk.m_active.size(), 1);
    QCOMPARE(trk.m_active[0].updateCount, 1);
    QCOMPARE(trk.m_active[0].missCount,   0);
}

void TrackerWorkerTest::repeatedDet_increasesUpdateCountAndTriggersSortTask_whenClassEnabled()
{
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.updateFramesY = 2;   // 触发阈值 Y=2

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));                      // 首帧丢弃
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));                             // update=1
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));                             // update=2 -> trigger

    QCOMPARE(spy.count(), 1);
    const auto args = spy.takeFirst();
    const SortTask task = args.at(0).value<SortTask>();
    QCOMPARE(task.finalClassId, 1);
    QVERIFY(task.trackId > 0);
    QVERIFY(!task.maskBeltRaster.empty());
    QCOMPARE(trk.m_active.size(), 0);   // 已被移出 active
    QCOMPARE(trk.m_ghosts.size(), 1);   // 入 ghost 池
}

void TrackerWorkerTest::repeatedDet_doesNotTrigger_whenClassDisabled()
{
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(2);      // 只启用 cls=2,但 det 是 cls=1
    cfg.updateFramesY = 2;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));

    QCOMPARE(spy.count(), 0);
}

void TrackerWorkerTest::missCount_reachesThresholdAndTriggers_ifUpdateAlreadyEnough()
{
    // 同时满足:update >= Y 或 miss >= X 都会触发,以 miss 达标为例。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.updateFramesY = 10;  // 故意很高,让 update 不起作用
    cfg.missFramesX   = 2;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));                  // 新建 track
    feedFrame(trk, makeFrame(200, 640, 480, {}));          // miss=1
    feedFrame(trk, makeFrame(300, 640, 480, {}));          // miss=2 -> 触发

    QCOMPARE(spy.count(), 1);
    const SortTask task = spy.takeFirst().at(0).value<SortTask>();
    QCOMPARE(task.finalClassId, 1);
}

void TrackerWorkerTest::ghostSuppression_preventsResortOfSameObject()
{
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.updateFramesY = 2;
    // 保证 ghost 不会立即越过 valve 线被 purge:
    // valveLineYb = realWidthMm + valveDistanceMm = 480 + 50 = 530mm
    // ghost bbox.y = 10 (px in belt raster),mmPerPx=2 => 20mm,远小于 530mm。
    cfg.dispatchedPoolClearMm = 10000.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    // 触发一次分拣,入 ghost 池。
    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    QCOMPARE(spy.count(), 1);

    // 再来一帧同位置 det,应该被 ghost 抑制(不新建 track)。
    feedFrame(trk, makeFrame(300, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    QCOMPARE(trk.m_active.size(), 0);
    // 不会再触发新的 SortTask
    QCOMPARE(spy.count(), 1);
}

void TrackerWorkerTest::ghostSuppression_hit_updatesGhostByMaskUnion()
{
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.updateFramesY = 2;
    cfg.dispatchedPoolClearMm = 10000.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);

    // 先让一个 track 触发分拣,进入 ghost 池
    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    QCOMPARE(trk.m_ghosts.size(), 1);
    QCOMPARE(trk.m_ghosts[0].bboxBeltRasterPx.x, 5);
    QCOMPARE(trk.m_ghosts[0].bboxBeltRasterPx.width, 20);

    // 后续命中 ghost 的检测向右偏移,应被抑制且把 ghost 融合扩展
    feedFrame(trk, makeFrame(300, 640, 480,
        {makeDet(1, 0.9f, 20, 10, 40, 40)}));
    QCOMPARE(trk.m_active.size(), 0);   // 仍被抑制,不新建 track
    QCOMPARE(trk.m_ghosts.size(), 1);
    QCOMPARE(trk.m_ghosts[0].bboxBeltRasterPx.x, 5);
    QCOMPARE(trk.m_ghosts[0].bboxBeltRasterPx.width, 25);
    QCOMPARE(cv::countNonZero(trk.m_ghosts[0].maskBeltRaster), 25 * 20);
    QCOMPARE(trk.m_ghosts[0].tCaptureMs, static_cast<qint64>(300));
}

void TrackerWorkerTest::associatedDet_mergesMaskWithHistoricalTrack()
{
    RuntimeConfig cfg = makeCfg();
    cfg.updateFramesY = 10;  // 避免第二次更新后立刻触发出轨
    cfg.iouThreshold  = 0.3f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);

    // 首帧丢弃
    feedFrame(trk, makeFrame(0, 640, 480, {}));

    // 第一次出现:新建 track
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));
    QCOMPARE(trk.m_active.size(), 1);
    QCOMPARE(trk.m_active[0].bboxBeltRasterPx.x, 5);
    QCOMPARE(trk.m_active[0].bboxBeltRasterPx.width, 20);

    // 第二次出现:同一目标向右偏移,应与历史 track 关联并做 union 融合
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 20, 10, 40, 40)}));
    QCOMPARE(trk.m_active.size(), 1);
    QCOMPARE(trk.m_active[0].updateCount, 2);

    // mm_per_px=2, 且 realLength/Width 与图像像素一一对应:
    // x: [10,50) -> [5,25), [20,60) -> [10,30), union => [5,30), width=25
    QCOMPARE(trk.m_active[0].bboxBeltRasterPx.x, 5);
    QCOMPARE(trk.m_active[0].bboxBeltRasterPx.width, 25);
    QCOMPARE(cv::countNonZero(trk.m_active[0].maskBeltRaster), 25 * 20);
}

void TrackerWorkerTest::maskIoU_zeroOnDisjointBboxes()
{
    cv::Mat a(10, 10, CV_8UC1, cv::Scalar(1));
    cv::Mat b(10, 10, CV_8UC1, cv::Scalar(1));
    cv::Rect ra(0, 0, 10, 10);
    cv::Rect rb(100, 100, 10, 10);
    QCOMPARE(TrackerWorker::maskIoU(a, ra, b, rb), 0.0f);
}

void TrackerWorkerTest::maskIoU_oneOnIdentical()
{
    cv::Mat a(10, 10, CV_8UC1, cv::Scalar(1));
    cv::Rect r(0, 0, 10, 10);
    QCOMPARE(TrackerWorker::maskIoU(a, r, a, r), 1.0f);
}

void TrackerWorkerTest::maskCoverage_zeroOnDisjointBboxes()
{
    cv::Mat a(10, 10, CV_8UC1, cv::Scalar(1));
    cv::Mat b(10, 10, CV_8UC1, cv::Scalar(1));
    cv::Rect ra(0, 0, 10, 10);
    cv::Rect rb(100, 100, 10, 10);
    QCOMPARE(TrackerWorker::maskCoverage(a, ra, b, rb), 0.0f);
}

void TrackerWorkerTest::maskCoverage_oneWhenAIsSubsetOfB()
{
    // A: 10x10 全 1,放在原点
    // B: 40x40 全 1,放在原点(把 A 完全包住)
    // |A∩B| = 100, min(|A|,|B|) = min(100, 1600) = 100, coverage = 1.0
    // |A∪B| = 1600, IoU = 100/1600 = 0.0625
    cv::Mat a(10, 10, CV_8UC1, cv::Scalar(1));
    cv::Mat b(40, 40, CV_8UC1, cv::Scalar(1));
    cv::Rect ra(0, 0, 10, 10);
    cv::Rect rb(0, 0, 40, 40);
    QCOMPARE(TrackerWorker::maskCoverage(a, ra, b, rb), 1.0f);
    // 同时确认 IoU 远低于阈值,体现"R1 必要性"
    QVERIFY(TrackerWorker::maskIoU(a, ra, b, rb) < 0.1f);
}

void TrackerWorkerTest::rasterizeToBelt_scalesPixelToMmCorrectly()
{
    RuntimeConfig cfg = makeCfg();
    cfg.realLengthMm      = 640.0f;    // pxToMmX = 1 mm/px
    cfg.realWidthMm       = 480.0f;    // pxToMmY = 1 mm/px
    cfg.maskRasterMmPerPx = 2.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);

    // 伪首帧以设 tOrigin
    feedFrame(trk, makeFrame(0, 640, 480, {}));

    DetectedObject det = makeDet(5, 0.8f, 40, 60, 80, 40);  // 40x60 像素 → 40x60 mm
    cv::Mat mask;
    cv::Rect bbox;
    float areaMm2 = 0.f;
    trk.rasterizeToBelt(det, 640, 480, /*tCaptureMs=*/0,
                        mask, bbox, areaMm2);
    // gx = round(40 / 2) = 20, gy = round(60 / 2) = 30,
    // gw = round(80 / 2) = 40, gh = round(40 / 2) = 20
    QCOMPARE(bbox.x,  20);
    QCOMPARE(bbox.y,  30);
    QCOMPARE(bbox.width,  40);
    QCOMPARE(bbox.height, 20);
    QCOMPARE(static_cast<int>(mask.rows), 20);
    QCOMPARE(static_cast<int>(mask.cols), 40);
    // 40 * 20 像素,每像素 4mm²
    QCOMPARE(areaMm2, 40.0f * 20.0f * 4.0f);
}

void TrackerWorkerTest::partialDet_mergesIntoFullTrack_viaCoverage()
{
    // R1 关键回归(§3.6):
    //   第 1 个真实帧:小 det 进入,新建 track。栅格 mask 10x10 全 1。
    //   第 2 个真实帧:大 det 把上一帧那块完全包住。栅格 mask 40x40 全 1。
    //   IoU(小,大) = 100/1600 = 0.0625 < iouThreshold(0.3)
    //   coverage  = 100/min(100,1600) = 1.0 >= 0.3
    //   修复前(只看 IoU)会被当作新物体新建第 2 条 track;
    //   修复后(max(IoU,coverage))应合并到同一 trackId。
    RuntimeConfig cfg = makeCfg();
    cfg.realLengthMm      = 640.0f;
    cfg.realWidthMm       = 480.0f;
    cfg.maskRasterMmPerPx = 2.0f;     // pxToMm=1, 栅格 = 像素/2
    cfg.iouThreshold      = 0.3f;
    cfg.updateFramesY     = 10;       // 不让第 2 帧立刻触发
    cfg.nominalSpeedMs    = 0.0f;     // 不外推位移,简化几何

    TrackerWorker trk;
    trk.onSessionStart(cfg);

    feedFrame(trk, makeFrame(0, 640, 480, {}));   // 伪首帧

    // 第 1 真实帧:像素 (30,30,20,20) -> 栅格 (15,15,10,10),area=100
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(/*classId*/1, 0.9f, 30, 30, 20, 20)}));
    QCOMPARE(trk.m_active.size(), 1);
    const int tidFirst = trk.m_active[0].trackId;
    QCOMPARE(trk.m_active[0].updateCount, 1);

    // 第 2 真实帧:像素 (10,10,80,80) -> 栅格 (5,5,40,40),area=1600,完全包住前者
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(/*classId*/1, 0.9f, 10, 10, 80, 80)}));

    // 关键断言:m_active 仍是 1,没有被拆成 2(R1 修复点);trackId 不变;updateCount=2
    QCOMPARE(trk.m_active.size(), 1);
    QCOMPARE(trk.m_active[0].trackId, tidFirst);
    QCOMPARE(trk.m_active[0].updateCount, 2);
    // 合并后的 bbox 应该是大那块的并集 (=大 det 自身,因为小是子集)
    QCOMPARE(trk.m_active[0].bboxBeltRasterPx, cv::Rect(5, 5, 40, 40));
}

void TrackerWorkerTest::partialDet_hitsGhostPool_viaCoverage()
{
    // R1 同步升级 ghost 抑制(§3.6):
    //   先让一个大 det 触发分拣,进入 ghost 池(40x40 全 1)。
    //   再来一个小 det(10x10),被大 ghost 完全包住:
    //   IoU=0.0625 < 0.3,但 coverage=1.0,应被 ghost 抑制,不新建 track,
    //   也不再触发新的 SortTask。
    //
    //   修复前(ghost 检查只看 IoU)会被当作新物体进 active,后续若达阈值会
    //   触发第 2 次 SortTask -> 重复分拣 bug。
    RuntimeConfig cfg = makeCfg();
    cfg.realLengthMm          = 640.0f;
    cfg.realWidthMm           = 480.0f;
    cfg.maskRasterMmPerPx     = 2.0f;
    cfg.iouThreshold          = 0.3f;
    cfg.updateFramesY         = 2;
    cfg.nominalSpeedMs        = 0.0f;
    cfg.dispatchedPoolClearMm = 10000.0f;  // 不让 ghost 被 purge
    cfg.enabledClassIds.insert(1);

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));   // 伪首帧

    // 用大 det 连续两帧触发分拣 (像素 (10,10,80,80) -> 栅格 (5,5,40,40))
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 80, 80)}));
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 80, 80)}));
    QCOMPARE(spy.count(), 1);            // 第 1 次分拣
    QCOMPARE(trk.m_active.size(), 0);
    QCOMPARE(trk.m_ghosts.size(), 1);

    // 现在来一个小 det,栅格 10x10 完全包在 ghost 内
    feedFrame(trk, makeFrame(300, 640, 480,
        {makeDet(1, 0.9f, 30, 30, 20, 20)}));

    // 关键断言:不新建 track、不触发新分拣
    QCOMPARE(trk.m_active.size(), 0);
    QCOMPARE(spy.count(), 1);
    // ghost 时间戳应被刷新到本帧 (§3.6 R1: 命中时也走 union 路径)
    QCOMPARE(trk.m_ghosts[0].tCaptureMs, static_cast<qint64>(300));
}

// ============================================================================
// R2 frameAnnotationReady 单测(§3.7)
// ============================================================================

void TrackerWorkerTest::r2_firstFrame_emitsBindingsWithFirstFrameGhostFlag()
{
    TrackerWorker trk;
    trk.onSessionStart(makeCfg());
    QSignalSpy spy(&trk, &TrackerWorker::frameAnnotationReady);

    DetectedFrame f = makeFrame(100, 640, 480, {
        makeDet(/*classId*/3, 0.9f, 10, 10, 40, 40),
        makeDet(/*classId*/7, 0.8f, 200, 100, 30, 30),
    });
    feedFrame(trk, f);

    QCOMPARE(spy.count(), 1);
    const auto args = spy.takeFirst();
    QCOMPARE(args.at(0).value<qint64>(), static_cast<qint64>(100));
    const auto bindings = args.at(1).value<QVector<DetTrackBinding>>();
    QCOMPARE(bindings.size(), 2);

    for (int i = 0; i < bindings.size(); ++i) {
        QCOMPARE(bindings[i].detIndex,          i);
        QCOMPARE(bindings[i].trackId,           -1);
        QCOMPARE(bindings[i].firstFrameGhost,   true);
        QCOMPARE(bindings[i].suppressedByGhost, false);
        QCOMPARE(bindings[i].isNewTrack,        false);
    }
    // bestClassId 应等于该 det 的 classId
    QCOMPARE(bindings[0].bestClassId, 3);
    QCOMPARE(bindings[1].bestClassId, 7);
}

void TrackerWorkerTest::r2_normalFrame_emptyDets_stillEmitsEmptyBindings()
{
    TrackerWorker trk;
    trk.onSessionStart(makeCfg());
    QSignalSpy spy(&trk, &TrackerWorker::frameAnnotationReady);

    // 首帧 dets 为空 -> emit 空 bindings(走首帧分支)
    feedFrame(trk, makeFrame(0, 640, 480, {}));
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.takeFirst().at(1).value<QVector<DetTrackBinding>>().size(), 0);

    // 后续 dets 为空 -> 主流程也 emit 空 bindings
    feedFrame(trk, makeFrame(100, 640, 480, {}));
    QCOMPARE(spy.count(), 1);
    const auto args = spy.takeFirst();
    QCOMPARE(args.at(0).value<qint64>(), static_cast<qint64>(100));
    QCOMPARE(args.at(1).value<QVector<DetTrackBinding>>().size(), 0);
}

void TrackerWorkerTest::r2_normalFrame_newAndAssociatedAndGhost_setsCorrectFields()
{
    // 这一用例覆盖 R2 三种状态位的设置:
    //   - isNewTrack:第一次进入 active
    //   - 关联成功:bestClassId 取累计面积 argmax
    //   - suppressedByGhost:命中已分拣池
    //
    // 时间线:
    //   t=0      : 伪首帧(无 det)
    //   t=100    : 大物体 A 在 (10,10,80,80)        -> 新建 track1 (isNewTrack)
    //   t=200    : 同 A 再次出现                    -> 关联成功 + 触发分拣 (Y=2)
    //              (此时 track1 进 ghost 池)
    //   t=300    : A 同位置再次出现 +
    //              新物体 B 在 (300,300,40,40)       -> A: suppressedByGhost
    //                                                  -> B: isNewTrack(track2)
    RuntimeConfig cfg = makeCfg();
    cfg.realLengthMm          = 640.0f;
    cfg.realWidthMm           = 480.0f;
    cfg.maskRasterMmPerPx     = 2.0f;
    cfg.iouThreshold          = 0.3f;
    cfg.updateFramesY         = 2;
    cfg.nominalSpeedMs        = 0.0f;
    cfg.dispatchedPoolClearMm = 10000.0f;
    cfg.enabledClassIds.insert(1);

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::frameAnnotationReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));   // 伪首帧 -> emit#1
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 80, 80)}));          // A 新建 -> emit#2
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 80, 80)}));          // A 关联触发 -> emit#3
    feedFrame(trk, makeFrame(300, 640, 480, {
        makeDet(1, 0.9f, 10, 10, 80, 80),               // A 命中 ghost
        makeDet(1, 0.9f, 300, 300, 40, 40),             // B 新建
    }));                                                // -> emit#4

    QCOMPARE(spy.count(), 4);

    // 取第 2 次:A 新建
    const auto frameNew = spy.at(1).at(1).value<QVector<DetTrackBinding>>();
    QCOMPARE(frameNew.size(), 1);
    QCOMPARE(frameNew[0].detIndex,          0);
    QVERIFY  (frameNew[0].trackId           > 0);
    QCOMPARE(frameNew[0].bestClassId,       1);
    QCOMPARE(frameNew[0].isNewTrack,        true);
    QCOMPARE(frameNew[0].suppressedByGhost, false);
    QCOMPARE(frameNew[0].firstFrameGhost,   false);
    const int trackId_A = frameNew[0].trackId;

    // 取第 3 次:A 关联(触发但 binding 在触发判定前就写好了,trackId 仍是 A)
    const auto frameAssoc = spy.at(2).at(1).value<QVector<DetTrackBinding>>();
    QCOMPARE(frameAssoc.size(), 1);
    QCOMPARE(frameAssoc[0].detIndex,          0);
    QCOMPARE(frameAssoc[0].trackId,           trackId_A);
    QCOMPARE(frameAssoc[0].bestClassId,       1);
    QCOMPARE(frameAssoc[0].isNewTrack,        false);
    QCOMPARE(frameAssoc[0].suppressedByGhost, false);
    QCOMPARE(frameAssoc[0].firstFrameGhost,   false);

    // 取第 4 次:A 被 ghost 抑制 + B 新建
    const auto frameMix = spy.at(3).at(1).value<QVector<DetTrackBinding>>();
    QCOMPARE(frameMix.size(), 2);

    // det0 = A,suppressedByGhost
    QCOMPARE(frameMix[0].detIndex,          0);
    QCOMPARE(frameMix[0].trackId,           -1);
    QCOMPARE(frameMix[0].bestClassId,       1);   // ghost.finalClassId
    QCOMPARE(frameMix[0].isNewTrack,        false);
    QCOMPARE(frameMix[0].suppressedByGhost, true);
    QCOMPARE(frameMix[0].firstFrameGhost,   false);

    // det1 = B,新建 track,trackId 不同于 A
    QCOMPARE(frameMix[1].detIndex,          1);
    QVERIFY  (frameMix[1].trackId           > 0);
    QVERIFY  (frameMix[1].trackId           != trackId_A);
    QCOMPARE(frameMix[1].bestClassId,       1);
    QCOMPARE(frameMix[1].isNewTrack,        true);
    QCOMPARE(frameMix[1].suppressedByGhost, false);
    QCOMPARE(frameMix[1].firstFrameGhost,   false);
}

// =============================================================================
// PR-3.1: F1 近阀触发 + 短窗口黑名单
//
// 测试配置基础:realWidthMm=480,fireImminentImageYRatio=0.5 → 触发线 240 mm。
//             mmPerPx=2,所以 raster 上的触发线 = raster gy+gh = 120。
// 像素 → 像素的 y 比例:imgH=480,pxToMmY=1.0,raster = round(y_px / 2)。
// 触发条件:像素 y + h ≥ 240。
// =============================================================================

void TrackerWorkerTest::f1_triggersWhenLeadingEdgeAtImageMidline()
{
    // 物体前沿恰好在视野中线(240 mm),F1 立刻触发,不需要等 miss / update。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio = 0.5f;   // 中线
    cfg.missFramesX            = 10;      // 大,确保只能靠 F1 触发
    cfg.updateFramesY          = 10;      // 大,确保只能靠 F1 触发

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));               // 首帧丢弃

    // det 在 y=200, h=40 → y+h=240(刚到中线)
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));

    QCOMPARE(spy.count(), 1);
    QCOMPARE(trk.m_active.size(), 0);                              // F1 触发后转 ghost
    QCOMPARE(trk.m_ghosts.size(), 1);
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);              // 同时入黑名单
}

void TrackerWorkerTest::f1_doesNotTriggerWhenLeadingEdgeAboveMidline()
{
    // 物体前沿远在中线之上(y+h=50 → 50 mm,中线 240 mm),F1 不触发,
    // miss/update 也不应触发 → 一直留在 active。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio = 0.5f;
    cfg.missFramesX            = 10;
    cfg.updateFramesY          = 10;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));

    // det 在 y=10, h=40 → y+h=50, 远在中线之上
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 10, 40, 40)}));

    QCOMPARE(spy.count(), 0);
    QCOMPARE(trk.m_active.size(), 1);                              // 留在 active
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 0);              // 黑名单空
}

void TrackerWorkerTest::f1_extrapolatesAcrossMidlineUnderSpeed()
{
    // 直接注入一条 track:bbox 当时的前沿在 140 mm(中线 240 还差 100),
    // 但 tCaptureMs 设到 1500ms 之前,带速 0.1 mm/ms → 外推 150 mm →
    // yb_lead_now = 290 mm,跨过中线 → F1 触发。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio = 0.5f;
    cfg.missFramesX            = 10;
    cfg.updateFramesY          = 10;
    cfg.nominalSpeedMs         = 0.0f;     // 兜底 0,只靠 m_lastSpeed

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);
    trk.m_firstFrame = false;              // 跳过首帧 ghost 处理

    TrackedObject t;
    t.trackId          = 1;
    // raster: gy=50, gh=20 → (50+20)*2 = 140 mm,在中线之下
    t.bboxBeltRasterPx = cv::Rect(5, 50, 20, 20);
    t.maskBeltRaster   = cv::Mat(20, 20, CV_8UC1, cv::Scalar(1));
    t.tCaptureMs       = pipeline::nowMs() - 1500;
    t.updateCount      = 1;
    t.missCount        = 0;
    t.classAreaAcc[1]  = 100.0f;
    trk.m_active.append(t);

    // 设带速 0.1 mm/ms,1500 ms 外推 = 150 mm
    SpeedSample s;
    s.tMs          = pipeline::nowMs();
    s.speedMmPerMs = 0.1f;
    s.valid        = true;
    trk.onSpeedSample(s);

    // 跑一帧空检测,触发循环会评估 active 轨迹
    feedFrame(trk, makeFrame(pipeline::nowMs(), 640, 480, {}));

    QCOMPARE(spy.count(), 1);                                      // F1 因外推过线触发
    QCOMPARE(trk.m_active.size(), 0);
}

void TrackerWorkerTest::f1_triggeredTrackEntersBlacklist()
{
    // F1 触发的轨迹要同时进 ghost 池和黑名单,且黑名单字段填得对。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio = 0.5f;
    cfg.missFramesX            = 10;
    cfg.updateFramesY          = 10;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    feedFrame(trk, makeFrame(0, 640, 480, {}));

    // det 在 y=200, h=40 → y+h=240(中线),F1 触发
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));

    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);
    const auto& bl = trk.m_recentlyFiredBlacklist.head();
    QVERIFY(bl.trackId > 0);
    QCOMPARE(bl.finalClassId,    1);
    QCOMPARE(bl.firedAtFrameSeq, qint64(2));   // 帧 0(首帧)+ 帧 1(触发帧)= 第 2 帧
    QCOMPARE(bl.tCaptureMs,      qint64(100));
    // raster bbox = (5, 100, 20, 20) — 跟 ghost 一致
    QCOMPARE(bl.bboxBeltRasterPx.x,      5);
    QCOMPARE(bl.bboxBeltRasterPx.y,      100);
    QCOMPARE(bl.bboxBeltRasterPx.width,  20);
    QCOMPARE(bl.bboxBeltRasterPx.height, 20);
}

void TrackerWorkerTest::f1_doesNotTriggerWhenRatioSetHigh()
{
    // 把 ratio 调到 0.99,触发线推到 475 mm。同一个 y=200, h=40 的 det
    // 不再过线,F1 不应触发(变成只能等 miss/update)。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio = 0.99f;    // 触发线 = 480 * 0.99 = 475.2 mm
    cfg.missFramesX            = 10;
    cfg.updateFramesY          = 10;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));     // 前沿 240 mm,远低于 475

    QCOMPARE(spy.count(), 0);
    QCOMPARE(trk.m_active.size(), 1);
}

void TrackerWorkerTest::blacklist_suppressesNextFrameDetectionOfSameObject()
{
    // F1 触发后,下一帧再来一个几乎同位置的 det,应该被黑名单丢弃 —
    // 不进 active、不触发新 SortTask、bindings 标 suppressedByBlacklist。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio       = 0.5f;
    cfg.recentFiredBlacklistFrames    = 2;
    cfg.recentFiredBlacklistThreshold = 0.20f;
    cfg.missFramesX                   = 10;
    cfg.updateFramesY                 = 10;
    cfg.dispatchedPoolClearMm         = 100000.0f;   // 别让 ghost 自然过期被 purge

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);
    QSignalSpy bspy(&trk, &TrackerWorker::frameAnnotationReady);

    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));    // F1 触发
    QCOMPARE(spy.count(), 1);
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);

    // 下一帧,同一物体仍在视野里
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));
    QCOMPARE(spy.count(), 1);                         // 不应再触发
    QCOMPARE(trk.m_active.size(), 0);                 // 不应新建 track

    // bindings 第 3 次(下标 2) 的第一个应标 suppressedByBlacklist=true
    const auto bindings = bspy.at(2).at(1).value<QVector<DetTrackBinding>>();
    QCOMPARE(bindings.size(), 1);
    QCOMPARE(bindings[0].suppressedByBlacklist, true);
    QCOMPARE(bindings[0].bestClassId,           1);
}

void TrackerWorkerTest::blacklist_entryRollsForwardWithNewObservation()
{
    // 黑名单命中后应该用本次检测做 union,更新条目的 bbox/mask/tCaptureMs。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio       = 0.5f;
    cfg.recentFiredBlacklistFrames    = 5;
    cfg.recentFiredBlacklistThreshold = 0.20f;
    cfg.missFramesX                   = 10;
    cfg.updateFramesY                 = 10;
    cfg.dispatchedPoolClearMm         = 100000.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);

    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));     // 初始 bbox raster=(5,100,20,20)

    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);
    QCOMPARE(trk.m_recentlyFiredBlacklist.head().bboxBeltRasterPx.x,      5);
    QCOMPARE(trk.m_recentlyFiredBlacklist.head().bboxBeltRasterPx.width,  20);
    QCOMPARE(trk.m_recentlyFiredBlacklist.head().tCaptureMs,              qint64(100));

    // 下一帧:相同物体向右偏移 (px x=20 → raster x=10),与黑名单 union 后扩展
    feedFrame(trk, makeFrame(200, 640, 480,
        {makeDet(1, 0.9f, 20, 200, 40, 40)}));

    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);
    const auto& bl = trk.m_recentlyFiredBlacklist.head();
    // union: x [5,25) ∪ [10,30) = [5,30) → width = 25
    QCOMPARE(bl.bboxBeltRasterPx.x,     5);
    QCOMPARE(bl.bboxBeltRasterPx.width, 25);
    QCOMPARE(bl.tCaptureMs,             qint64(200));   // 滚动到最新帧
}

void TrackerWorkerTest::blacklist_expiresAfterConfiguredFrames()
{
    // 触发后跑足 recentFiredBlacklistFrames 帧,黑名单应被自动清空。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio       = 0.5f;
    cfg.recentFiredBlacklistFrames    = 2;
    cfg.recentFiredBlacklistThreshold = 0.20f;
    cfg.missFramesX                   = 10;
    cfg.updateFramesY                 = 10;
    cfg.dispatchedPoolClearMm         = 100000.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);

    feedFrame(trk, makeFrame(0, 640, 480, {}));               // 帧 1(首帧)
    feedFrame(trk, makeFrame(100, 640, 480,
        {makeDet(1, 0.9f, 10, 200, 40, 40)}));                     // 帧 2(F1 触发,入黑名单)
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);

    feedFrame(trk, makeFrame(200, 640, 480, {}));             // 帧 3,黑名单还在(差 1)
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);

    feedFrame(trk, makeFrame(300, 640, 480, {}));             // 帧 4,差 >= 2,过期
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 0);
}

void TrackerWorkerTest::adaptiveBlacklistUsesCaptureTime()
{
    RuntimeConfig cfg = makeCfg();
    cfg.adaptiveBlacklist = true;
    cfg.blacklistMaxAgeMs = 250;
    cfg.recentFiredBlacklistFrames = 1;
    cfg.fireImminentImageYRatio = 0.5f;
    TrackerWorker trk;
    trk.onSessionStart(cfg);
    feedFrame(trk, makeFrame(0, 640, 480, {}));
    feedFrame(trk, makeFrame(100, 640, 480, {makeDet(1, 0.9f, 10, 200, 40, 40)}));
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);
    feedFrame(trk, makeFrame(200, 640, 480, {}));
    QCOMPARE(trk.m_recentlyFiredBlacklist.size(), 1);
    feedFrame(trk, makeFrame(351, 640, 480, {}));
    QVERIFY(trk.m_recentlyFiredBlacklist.isEmpty());
}

void TrackerWorkerTest::blacklist_catchesDetMissedByGhostThreshold()
{
    // 构造一个特殊场景:det 跟 ghost / 黑名单的 IoU 都在 0.20–0.30 之间。
    // ghost 0.30 阈值漏掉、黑名单 0.20 阈值兜住 → det 仍被抑制不新建 track。
    RuntimeConfig cfg = makeCfg();
    cfg.enabledClassIds.insert(1);
    cfg.fireImminentImageYRatio       = 0.99f;     // 关掉 F1,只测黑名单
    cfg.iouThreshold                  = 0.30f;     // ghost 阈值
    cfg.recentFiredBlacklistFrames    = 5;
    cfg.recentFiredBlacklistThreshold = 0.20f;     // 比 ghost 松一档
    cfg.missFramesX                   = 10;
    cfg.updateFramesY                 = 10;
    cfg.dispatchedPoolClearMm         = 100000.0f;

    TrackerWorker trk;
    trk.onSessionStart(cfg);
    QSignalSpy spy(&trk, &TrackerWorker::sortTaskReady);
    trk.m_firstFrame = false;

    // 注入一条 ghost(20×20)和一条同位置的黑名单条目
    DispatchedGhost g;
    g.bboxBeltRasterPx = cv::Rect(0, 0, 20, 20);
    g.maskBeltRaster   = cv::Mat(20, 20, CV_8UC1, cv::Scalar(1));
    g.tCaptureMs       = 100;
    g.finalClassId     = 1;
    trk.m_ghosts.push_back(g);

    TrackerWorker::RecentlyFiredEntry bl;
    bl.trackId          = 99;
    bl.bboxBeltRasterPx = cv::Rect(0, 0, 20, 20);
    bl.maskBeltRaster   = cv::Mat(20, 20, CV_8UC1, cv::Scalar(1));
    bl.tCaptureMs       = 100;
    bl.firedAtFrameSeq  = 1;
    bl.finalClassId     = 1;
    trk.m_recentlyFiredBlacklist.enqueue(bl);

    // 构造 det:跟 ghost 重叠到 IoU ∈ [0.20, 0.30) 区间。
    // 原本 ghost = 20×20=400, 错位 11 cells 后重叠 = 9×20=180,
    //   union = 400+400-180=620, IoU=180/620≈0.29 → < 0.30 漏掉
    //   coverage = 180/min(400,400)=180/400=0.45 → 但被取 max(IoU, cov) → 0.45 仍 > 0.30
    // 用 coverage 反而能命中。改成 det 完全偏到一边:
    //   det = (16, 0, 20, 20),与 ghost 重叠 = 4 cols × 20 = 80
    //   IoU = 80 / (400+400-80) = 80/720 ≈ 0.111
    //   coverage = 80 / 400 = 0.2
    //   max = 0.2  -> ghost 0.30 阈值漏掉,黑名单 0.20 兜住
    DetectedObject d = makeDet(1, 0.9f, 32, 0, 40, 40);     // raster=(16,0,20,20)
    feedFrame(trk, makeFrame(200, 640, 480, {d}));

    QCOMPARE(spy.count(), 0);
    QCOMPARE(trk.m_active.size(), 0);                          // 没新建 track
    // (ghost 没命中所以 ghost.bbox 不会因 union 扩张)
    QCOMPARE(trk.m_ghosts[0].bboxBeltRasterPx.width, 20);
    // 黑名单滚动更新到 union 后位置
    QCOMPARE(trk.m_recentlyFiredBlacklist.head().bboxBeltRasterPx.width, 36);
}

// =============================================================================
// 现场调参 setter — clamp 行为
// =============================================================================

void TrackerWorkerTest::onSetFireImminentImageYRatio_updatesAndClamps()
{
    TrackerWorker trk;
    trk.onSessionStart(makeCfg());

    trk.onSetFireImminentImageYRatio(0.3f);
    QCOMPARE(trk.m_cfg.fireImminentImageYRatio, 0.3f);

    trk.onSetFireImminentImageYRatio(1.5f);                // 超上限
    QCOMPARE(trk.m_cfg.fireImminentImageYRatio, 1.0f);

    trk.onSetFireImminentImageYRatio(-0.2f);               // 超下限
    QCOMPARE(trk.m_cfg.fireImminentImageYRatio, 0.0f);
}

void TrackerWorkerTest::onSetValveDistanceMm_updatesAndClamps()
{
    TrackerWorker trk;
    trk.onSessionStart(makeCfg());

    trk.onSetValveDistanceMm(800.0f);
    QCOMPARE(trk.m_cfg.valveDistanceMm, 800.0f);

    trk.onSetValveDistanceMm(10000.0f);                    // 超上限
    QCOMPARE(trk.m_cfg.valveDistanceMm, 5000.0f);

    trk.onSetValveDistanceMm(10.0f);                       // 超下限
    QCOMPARE(trk.m_cfg.valveDistanceMm, 50.0f);
}

// =============================================================================
// B1 last-good-value hold:无效 SpeedSample 不能擦掉最近一次有效速度
// =============================================================================

void TrackerWorkerTest::speedSample_invalidSample_doesNotResetLastSpeed()
{
    // 编码器偶发短帧 / 超时会 emit s.valid=false。Tracker 必须保留上一次
    // 有效速度,否则 currentSpeedMmPerMs() 在 extrapolateBbox / F1 / makeSortTask
    // 里都会回退到 cfg.nominalSpeedMs,造成关联用错速度和喷阀时刻系统性偏差。
    RuntimeConfig cfg = makeCfg();
    cfg.nominalSpeedMs = 0.0f;     // 让 fallback 失败时返回 0,便于断言区分
    TrackerWorker trk;
    trk.onSessionStart(cfg);

    // 灌一次有效速度 0.7
    SpeedSample good;
    good.valid = true; good.tMs = pipeline::nowMs(); good.speedMmPerMs = 0.7f;
    trk.onSpeedSample(good);
    QCOMPARE(trk.m_lastSpeed.valid, true);
    QCOMPARE(trk.m_lastSpeed.speedMmPerMs, 0.7f);
    QCOMPARE(trk.currentSpeedMmPerMs(), 0.7f);

    // invalid 不能擦
    SpeedSample bad;
    bad.valid = false; bad.tMs = pipeline::nowMs(); bad.speedMmPerMs = 0.0f;
    trk.onSpeedSample(bad);
    QCOMPARE(trk.m_lastSpeed.valid, true);
    QCOMPARE(trk.m_lastSpeed.speedMmPerMs, 0.7f);
    QCOMPARE(trk.currentSpeedMmPerMs(), 0.7f);   // 不退化到 nominal=0
}

QObject* makeTrackerWorkerTest() { return new TrackerWorkerTest; }

#include "test_tracker_worker.moc"
