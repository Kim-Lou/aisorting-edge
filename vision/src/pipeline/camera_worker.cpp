#include "pipeline/camera_worker.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QRandomGenerator>
#include <cstring>

#include "infra/logger.h"
#include "pipeline/pipeline_clock.h"
#include <MvCameraControl.h>
#include <QCoreApplication>

namespace {
constexpr int kGrabTimeoutMs    = 100;
// 连续丢帧累计到该阈值,或距上次告警超过 kDropWarnWindowMs 都会再发一次告警。
constexpr int  kDropWarnThresh  = 5;
constexpr int  kDropWarnWindowMs = 2000;
}

CameraWorker::CameraWorker(QObject* parent)
    : QObject(parent)
{
    m_tickTimer = new QTimer(this);
    m_tickTimer->setTimerType(Qt::PreciseTimer);
    connect(m_tickTimer, &QTimer::timeout, this, &CameraWorker::onTick);
}

CameraWorker::~CameraWorker()
{
    sessionStop();
}

void CameraWorker::sessionStart(const RuntimeConfig& cfg)
{
    if (m_sessionActive) {
        LOG_INFO("CameraWorker::sessionStart called while already active; restarting");
        sessionStop();
    }

    // soft_fps<=0 视为非法,兜底为 2Hz。
    const int fps = cfg.softFps > 0 ? cfg.softFps : 2;
    m_intervalMs = std::max(1, 1000 / fps);

    m_saveRaw        = cfg.saveRaw;
    m_rawSampleRatio = std::max(0.0f, std::min(1.0f, cfg.rawSampleRatio));
    m_saveDir        = QCoreApplication::applicationDirPath() + cfg.saveDir;
    if (m_saveRaw && !m_saveDir.isEmpty()) {
        QDir().mkpath(m_saveDir);
    }

    if (!openCameraLocked(cfg.cameraIp)) {
        emit cameraError(QStringLiteral("CameraWorker: open failed (ip=%1)").arg(cfg.cameraIp));
        return;
    }

    // hw_fps 仅影响相机内部采集速率,软件节流保证 tick 拉取节奏。
    if (cfg.cameraHwFps > 0) {
        MV_CC_SetBoolValue(m_hCam, "AcquisitionFrameRateEnable", true);
        MV_CC_SetFloatValue(m_hCam, "AcquisitionFrameRate", (float)cfg.cameraHwFps);
    }

    m_inFlight.store(0);
    m_lastCaptureMs    = -1;
    m_frameCounter     = 0;
    m_droppedSinceWarn = 0;
    m_lastWarnMs       = -1;
    m_sessionActive    = true;
    m_tickTimer->start(m_intervalMs);
    LOG_INFO(QString("CameraWorker started ip=%1 soft_fps=%2 (tick=%3ms) save_raw=%4 ratio=%5")
             .arg(cfg.cameraIp).arg(fps).arg(m_intervalMs)
             .arg(m_saveRaw ? "1" : "0").arg(m_rawSampleRatio));
}

void CameraWorker::sessionStop()
{
    if (m_tickTimer && m_tickTimer->isActive()) {
        m_tickTimer->stop();
    }
    closeCameraLocked();
    m_inFlight.store(0);
    m_sessionActive    = false;
    m_droppedSinceWarn = 0;
    m_lastWarnMs       = -1;
}

bool CameraWorker::probeConnection(const QString& ip)
{
    // MVS 允许多次 Initialize(幂等),这里仅做枚举检查,不打开设备。
    if (MV_CC_Initialize() != MV_OK) return false;
    MV_CC_DEVICE_INFO_LIST devList = {0};
    MV_CC_EnumDevices(MV_GIGE_DEVICE, &devList);
    for (unsigned i = 0; i < devList.nDeviceNum; ++i) {
        MV_CC_DEVICE_INFO* dev = devList.pDeviceInfo[i];
        if (!dev || dev->nTLayerType != MV_GIGE_DEVICE) continue;
        MV_GIGE_DEVICE_INFO* gig = &dev->SpecialInfo.stGigEInfo;
        const QString camIp = QString("%1.%2.%3.%4")
            .arg((gig->nCurrentIp >> 24) & 0xFF)
            .arg((gig->nCurrentIp >> 16) & 0xFF)
            .arg((gig->nCurrentIp >> 8) & 0xFF)
            .arg(gig->nCurrentIp & 0xFF);
        if (camIp == ip) return true;
    }
    return false;
}

void CameraWorker::onFrameConsumed()
{
    int prev = m_inFlight.fetch_sub(1);
    if (prev <= 0) {
        m_inFlight.store(0);
    }
}

void CameraWorker::onTick()
{
    if (!m_sessionActive || !m_hCam) return;

    // F10 反压:下游忙则跳过本轮,累计并按窗口告警;不做静默丢帧。
    if (m_inFlight.load() >= kInFlightMax) {
        m_droppedSinceWarn++;
        const qint64 nowMs = pipeline::nowMs();
        const bool timeExceeded = (m_lastWarnMs < 0) ||
                                  (nowMs - m_lastWarnMs >= kDropWarnWindowMs);
        if (m_droppedSinceWarn >= kDropWarnThresh && timeExceeded) {
            emit warning(QStringLiteral("Camera backpressure: dropped %1 ticks")
                         .arg(m_droppedSinceWarn));
            LOG_INFO(QString("CameraWorker backpressure dropped=%1").arg(m_droppedSinceWarn));
            m_droppedSinceWarn = 0;
            m_lastWarnMs       = nowMs;
        }
        return;
    }

    QImage img;
    qint64 tCapture = 0;
    QString timeStr;
    if (!grabOneFrame(img, tCapture, timeStr)) {
        return;
    }

    m_inFlight.fetch_add(1);
    // F16:根据 save_raw + 采样比决定是否落盘。命中则返回绝对路径,YoloWorker 据此同名落盘 result。
    const QString rawPath = trySaveRawFrame(img, tCapture, timeStr);
    m_frameCounter++;

    LOG_INFO(QString("**frameReadySig tNow = %1").arg(pipeline::nowMs()));
    emit frameReadySig(img, tCapture, rawPath);
}

QString CameraWorker::trySaveRawFrame(const QImage& img, qint64 tCaptureMs, QString timeStr)
{
    if (!m_saveRaw || m_rawSampleRatio <= 0.0f || m_saveDir.isEmpty() || img.isNull()) {
        return QString();
    }
    QString safeTimeStr = timeStr;

    safeTimeStr.replace("-", "");
    safeTimeStr.replace(":", "");
    safeTimeStr.replace(" ", "_");
    safeTimeStr.replace(".", "_");
    const double roll = QRandomGenerator::global()->generateDouble();
    if (roll >= static_cast<double>(m_rawSampleRatio)) {
        return QString();
    }
//    const QString tsDir = QDateTime::fromMSecsSinceEpoch(tCaptureMs)
//                              .toString("yyyyMMdd");

    const QString tsDir = QDateTime::currentDateTime().toString("yyyyMMdd");

    const QString dir = QStringLiteral("%1/%2").arg(m_saveDir, tsDir);
    QDir().mkpath(dir);

    const QString path = QStringLiteral("%1/raw_%2_%3.jpg")
        .arg(dir)
        .arg(tsDir)
        .arg(m_frameCounter, 6, 10, QChar('0'));
    if (!img.save(path, "JPG", 90)) {
        LOG_ERROR(QString("CameraWorker: save raw failed %1").arg(path));
        return QString();
    }
    return path;
}

bool CameraWorker::openCameraLocked(const QString& ip)
{
    try {
        int nRet = MV_CC_Initialize();
        if (nRet != MV_OK) {
            LOG_ERROR(QString("MV_CC_Initialize fail 0x%1").arg(nRet, 0, 16));
            return false;
        }

        MV_CC_DEVICE_INFO_LIST devList = {0};
        MV_CC_EnumDevices(MV_GIGE_DEVICE, &devList);
        if (devList.nDeviceNum == 0) {
            LOG_ERROR("No camera found");
            return false;
        }

        MV_CC_DEVICE_INFO* target = nullptr;
        for (unsigned i = 0; i < devList.nDeviceNum; ++i) {
            MV_CC_DEVICE_INFO* dev = devList.pDeviceInfo[i];
            if (dev->nTLayerType != MV_GIGE_DEVICE) continue;
            MV_GIGE_DEVICE_INFO* gig = &dev->SpecialInfo.stGigEInfo;
            const QString camIp = QString("%1.%2.%3.%4")
                .arg((gig->nCurrentIp >> 24) & 0xFF)
                .arg((gig->nCurrentIp >> 16) & 0xFF)
                .arg((gig->nCurrentIp >> 8) & 0xFF)
                .arg(gig->nCurrentIp & 0xFF);
            if (camIp == ip) { target = dev; break; }
        }
        if (!target) {
            LOG_ERROR(QString("Target IP camera not found: %1").arg(ip));
            return false;
        }

        if (MV_CC_CreateHandle(&m_hCam, target) != MV_OK) { LOG_ERROR("MV_CC_CreateHandle fail"); return false; }
        if (MV_CC_OpenDevice(m_hCam) != MV_OK)           { LOG_ERROR("MV_CC_OpenDevice fail");   return false; }

        MV_CC_SetEnumValue(m_hCam, "PixelFormat", PixelType_Gvsp_BGR8_Packed);
        MV_CC_SetEnumValue(m_hCam, "ExposureAuto", 0);
        MV_CC_SetFloatValue(m_hCam, "ExposureTime", 1000.0f);
        MV_CC_SetEnumValue(m_hCam, "BalanceWhiteAuto", MV_BALANCEWHITE_AUTO_ONCE);
        MV_CC_SetEnumValue(m_hCam, "AcquisitionMode", 2);
        MV_CC_SetEnumValue(m_hCam, "TriggerMode", 0);
        MV_CC_StartGrabbing(m_hCam);
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR(QString("CameraWorker open exception: %1").arg(e.what()));
        return false;
    }
}

void CameraWorker::closeCameraLocked()
{
    if (m_hCam) {
        MV_CC_StopGrabbing(m_hCam);
        MV_CC_CloseDevice(m_hCam);
        MV_CC_DestroyHandle(m_hCam);
        m_hCam = nullptr;
    }
    delete[] m_rgbBuffer;
    m_rgbBuffer     = nullptr;
    m_rgbBufferSize = 0;
}

bool CameraWorker::grabOneFrame(QImage& outImg, qint64& outCaptureMs, QString& timeStr)
{
    // ============================================================
    // (1) DRAIN: 把 SDK FIFO 队列里堆积的旧帧全部吸出来释放, 只保留最新一帧.
    //     原行为是"每 tick 取队列头(最老的)"——hwFps=6 + softFps=2 时 buffer 持
    //     续堆积到 SDK 上限, 我们处理的永远是 ~250 ms 前的旧帧 (实测 30 帧 Δframe
    //     严格等于 3, 即每 tick 我们都消费"3 帧前的那一帧"). drain 之后处理的是
    //     "最新的一帧", buffer 老化从 250 ms 降到 ≤ 1 个硬件帧周期 (~167 ms 上
    //     限, 平均 80 ms).
    //     用 timeout=0 立即返回, 循环直到 buffer 空 (返回 MV_E_NODATA).
    //     每取到新一帧就 free 掉之前留着的 latest, 保持只占 1 帧内存.
    // ============================================================
    MV_FRAME_OUT latest       = {0};
    bool         gotAny       = false;
    int          drainedCount = 0;     // 仅诊断: 本 tick drain 掉了几帧 (期望 1~3)

    {
        MV_FRAME_OUT tmp = {0};
        while (MV_CC_GetImageBuffer(m_hCam, &tmp, 0 /*no wait*/) == MV_OK) {
            if (gotAny) {
                MV_CC_FreeImageBuffer(m_hCam, &latest);
                drainedCount++;
            }
            latest = tmp;
            gotAny = true;
        }
    }

    // (1.b) buffer 当时为空 → 退回阻塞模式等下一帧 (= 原来的 100 ms timeout 行为)
    if (!gotAny) {
        if (MV_CC_GetImageBuffer(m_hCam, &latest, kGrabTimeoutMs) != MV_OK) {
            return false;
        }
    }

    // ============================================================
    // (2) outCaptureMs 锚到 nHostTimeStamp (= 帧真正进 SDK 的时刻),
    //     不是 grabOneFrame 返回时刻. 后者比前者晚一个 buffer 老化时间, 会让
    //     dispatcher 的 tOpenStart 在物理 unix 上系统性晚同样多 (实测 263 ms),
    //     等价于喷阀晚开 263 ms × speed 的距离 (快带 80 m/min ≈ 352 mm).
    //     注: nHostTimeStamp 实测单位是 ms-since-unix-epoch (1778812539703 =
    //     2026-05-15 10:35:39.703 +08), 不是注释里之前写的 "ns"; 旧代码 / 1e6
    //     的隐式换算也是错的, 这里改为直接当 ms 用.
    // ============================================================
    const qint64 hostMsEpoch = static_cast<qint64>(latest.stFrameInfo.nHostTimeStamp);
    const qint64 unixNowMs   = QDateTime::currentMSecsSinceEpoch();
    const qint64 pipelineNow = pipeline::nowMs();
    const qint64 sdkDelayMs  = unixNowMs - hostMsEpoch;
    constexpr qint64 kMaxSaneDelayMs = 1000;

    if (hostMsEpoch > 0 && sdkDelayMs >= 0 && sdkDelayMs <= kMaxSaneDelayMs) {
        // 把 pipeline 时间往回拨"SDK 收到帧 → 现在"的延迟,
        // 等价于 outCaptureMs = nHostTimeStamp 在 pipeline 时钟里的等效值.
        outCaptureMs = pipelineNow - sdkDelayMs;
    } else {
        // SDK 没给 host timestamp 或主机时钟跳变 → 退回旧逻辑, 不做修正
        outCaptureMs = pipelineNow;
        LOG_WARN(QString("camera tCapture: nHostTimeStamp anchor fallback "
                         "(hostMs=%1 unixNow=%2 delay=%3)")
                 .arg(hostMsEpoch).arg(unixNowMs).arg(sdkDelayMs));
    }

    // [TIMING] A1 相机段: 修正前后都打出来便于 offline 对账。
    //   - tNow         : pipeline::nowMs() 取在 grab 返回之后 (仅诊断用)
    //   - outCapture   : 修正后下游 Tracker / Dispatcher 用的基准
    //   - sdkDelay     : SDK→我们 的延迟 (期望 0~150 ms; > 300 ms 说明 polling 跟不上)
    //   - hostMsEpoch  : nHostTimeStamp 原值 (ms since unix epoch)
    //   - devTsNs      : 相机硬件时钟 — 与本机时钟有恒定偏移,只能看相对差
    //   - frameId      : nFrameNum,帮我们识别是否有连续帧被驱动缓冲压在队头
    //   - drained      : 本 tick drain 掉了几帧 (期望 1~3, 持续 > 5 说明 softFps 太低)
    {
        const quint64 devTsNs = (static_cast<quint64>(latest.stFrameInfo.nDevTimeStampHigh) << 32)
                                | static_cast<quint64>(latest.stFrameInfo.nDevTimeStampLow);
        LOG_INFO(QString("[TIMING] camera tNow=%1 outCapture=%2 sdkDelay=%3 "
                         "hostMsEpoch=%4 devTsNs=%5 frameId=%6 nFrameLen=%7 drained=%8")
                 .arg(pipelineNow)
                 .arg(outCaptureMs)
                 .arg(sdkDelayMs)
                 .arg(hostMsEpoch)
                 .arg(devTsNs)
                 .arg(latest.stFrameInfo.nFrameNum)
                 .arg(latest.stFrameInfo.nFrameLen)
                 .arg(drainedCount));
    }

    const int width  = latest.stFrameInfo.nWidth;
    const int height = latest.stFrameInfo.nHeight;
    const int rgbNeed = width * height * 3;

    if (m_rgbBufferSize < rgbNeed) {
        delete[] m_rgbBuffer;
        m_rgbBuffer     = new unsigned char[rgbNeed];
        m_rgbBufferSize = rgbNeed;
    }

    MV_CC_PIXEL_CONVERT_PARAM cvt = {};
    cvt.nWidth           = width;
    cvt.nHeight          = height;
    cvt.pSrcData         = latest.pBufAddr;
    cvt.nSrcDataLen      = latest.stFrameInfo.nFrameLen;
    cvt.enSrcPixelType   = latest.stFrameInfo.enPixelType;
    cvt.enDstPixelType   = PixelType_Gvsp_RGB8_Packed;
    cvt.pDstBuffer       = m_rgbBuffer;
    cvt.nDstBufferSize   = rgbNeed;

    if (MV_CC_ConvertPixelType(m_hCam, &cvt) != MV_OK) {
        MV_CC_FreeImageBuffer(m_hCam, &latest);
        return false;
    }

    // QImage 构造时要 copy,因为 m_rgbBuffer 马上会被下一帧覆写。
    outImg = QImage(m_rgbBuffer, width, height, QImage::Format_RGB888).copy();
    MV_CC_FreeImageBuffer(m_hCam, &latest);
    return true;
}
