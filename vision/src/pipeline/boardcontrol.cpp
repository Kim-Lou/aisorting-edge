#include "pipeline/boardcontrol.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QMutexLocker>
#include <QThread>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

#include "infra/logger.h"
#include "pipeline/pipeline_clock.h"
#include <QDateTime>
int boardControl::count = 1;
namespace {

constexpr int kEncoderWarnFailureThreshold = 3;

}  // namespace

// ============================================================================
// ctor / dtor
// ============================================================================
boardControl::boardControl(QObject *parent)
    : QObject(parent)
{
}

boardControl::~boardControl()
{
    closeSerial();
}

// ============================================================================
// 串口底层
// ============================================================================

// static
constexpr int    boardControl::kFrameGapMs;
constexpr qint64 boardControl::kEncoderYieldWindowMs;

bool boardControl::openSerial()
{
    int jud = 0;
    while (true) {
        m_fd = ::open(m_dev.toLocal8Bit().data(),
                      O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (m_fd < 0 && jud == 0) {
            jud++;
            m_dev = "/dev/ttyUSB1";
            continue;
        }
        if (m_fd < 0 && jud == 1) {
            LOG_ERROR("boardControl: open serial failed for ttyUSB0/ttyUSB1");
            emit errorOccured("open serial failed");
            return false;
        }
        break;
    }

    termios tty{};
    tcgetattr(m_fd, &tty);
    cfmakeraw(&tty);
    cfsetispeed(&tty, B115200);
    cfsetospeed(&tty, B115200);
    tty.c_cflag |= (CLOCAL | CREAD);
    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;
    tty.c_cc[VMIN]  = 0;
    tty.c_cc[VTIME] = 0;
    tcflush(m_fd, TCIOFLUSH);
    tcsetattr(m_fd, TCSANOW, &tty);
    return true;
}

void boardControl::closeSerial()
{
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

bool boardControl::writeFrame(const QByteArray& frame)
{
    if (m_fd < 0) return false;

    // 公共入口:获取事务锁后委托给 writeFrameLocked。仅写一帧,加完锁立即释放。
    // 事务级使用方(requestEncoderSpeed / onValveTick)应自己 QMutexLocker,
    // 然后调 writeFrameLocked,避免一次事务里多次抢锁。
    QMutexLocker locker(&m_busMutex);
    return writeFrameLocked(frame);
}

bool boardControl::writeFrameLocked(const QByteArray& frame)
{
    if (m_fd < 0) return false;

    // 协议 §5: 帧与帧之间间隔 ≥10ms。差额不够就阻塞这条线程到补齐。
    // 注意: m_busMutex 期间 boardThread 的事件循环已经被阻塞,这段 sleep
    // 不会让阀 tick 抢到机会乱序。
    const qint64 wait = computeFrameGapWaitMs(m_lastTxMs, pipeline::nowMs(), kFrameGapMs);
    if (wait > 0) QThread::msleep(static_cast<unsigned long>(wait));

    LOG_INFO(QString("[%1] frame = %2")
             .arg(QDateTime::currentDateTime()
                  .toString("yyyy-MM-dd hh:mm:ss.zzz"))
             .arg(QString(frame.toHex(' ').toUpper())));
    QByteArray target;
    target.append(char(0xAA));
    target.append(char(0x55));
    target.append(char(0x11));
    target.append(char(0x03));
    target.append(char(0x03));
    target.append(char(0x0A));
    target.append(char(0x21));
    target.append(char(0x55));
    target.append(char(0xAA));


    const ssize_t ret = ::write(m_fd, frame.constData(), frame.size());

    if (frame != target)
    {
        if (frame.size() >= 4 &&
            static_cast<quint8>(frame[frame.size() - 4]) == 0x01)
        {
            LOG_INFO(QString("Board-writeFrameLocked-Count:%1 tNow=%2").arg(count).arg(pipeline::nowMs()));
            count++;
        }
    }

    tcdrain(m_fd);
    m_lastTxMs = pipeline::nowMs();
    return ret == frame.size();
}

// static
qint64 boardControl::computeFrameGapWaitMs(qint64 lastTxMs, qint64 now, int gapMs)
{
    if (lastTxMs <= 0) return 0;
    const qint64 elapsed = now - lastTxMs;
    const qint64 wait    = static_cast<qint64>(gapMs) - elapsed;
    return wait > 0 ? wait : 0;
}

bool boardControl::readFrame(QByteArray& frame, int timeoutMs)
{
    static const QByteArray kHead("\xAA\x55\x11\x05\x03\x0A", 6);
    static const QByteArray kTail("\x55\xAA", 2);
    static constexpr int kFrameLen = 11;

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(m_fd, &rfds);
        timeval tv{};
        tv.tv_sec  = 0;
        tv.tv_usec = 20 * 1000;
        int sel = select(m_fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel > 0) {
            char buf[64];
            int n = ::read(m_fd, buf, sizeof(buf));
            if (n > 0) {
                m_rxBuffer.append(buf, n);
            } else if (errno != EAGAIN) {
                LOG_ERROR(QString("boardControl::readFrame read error %1")
                          .arg(std::strerror(errno)));
            }
        }

        while (true) {
            int headPos = m_rxBuffer.indexOf(kHead);
            if (headPos < 0) {
                if (m_rxBuffer.size() > 64) m_rxBuffer.clear();
                break;
            }
            if (m_rxBuffer.size() < headPos + kFrameLen) break;
            QByteArray one = m_rxBuffer.mid(headPos, kFrameLen);
            if (!one.endsWith(kTail)) {
                m_rxBuffer.remove(0, headPos + 1);
                continue;
            }
            frame = one;
            m_rxBuffer.remove(0, headPos + kFrameLen);
            return true;
        }
    }
    return false;
}

// ============================================================================
// 初始化 / Session
// ============================================================================
void boardControl::initSerial()
{
    if (!openSerial()) {
        LOG_ERROR("boardControl: initSerial failed");
        return;
    }

    m_valveTick = new QTimer(this);
    m_valveTick->setTimerType(Qt::PreciseTimer);
    connect(m_valveTick, &QTimer::timeout, this, &boardControl::onValveTick);

    m_encoderTick = new QTimer(this);
    connect(m_encoderTick, &QTimer::timeout, this, &boardControl::onEncoderTick);
    // 启动即开始轮询编码器(与 session 解耦,便于 UI 侧速度显示始终生效)。
    m_encoderTick->start(m_encoderRequestIntervalMs);
}

void boardControl::onSessionStart(const RuntimeConfig& cfg)
{
    m_valveTickIntervalMs      = std::max(1, cfg.tickIntervalMs);
    m_encoderRequestIntervalMs = std::max(50, cfg.encoderRequestIntervalMs);
    m_encoderRawToMPerMin      = cfg.encoderRawToMPerMin;
    m_channelsPerBoard         = std::max(1, cfg.valveChannelsPerBoard);
    m_encoderConsecutiveFailures = 0;

    if (m_encoderTick) {
        if (m_encoderTick->interval() != m_encoderRequestIntervalMs) {
            m_encoderTick->start(m_encoderRequestIntervalMs);
        }
    }
    if (m_valveTick) {
        m_valveTick->start(m_valveTickIntervalMs);
    }
    m_sessionActive = true;
    m_pending.clear();
    LOG_INFO(QString("boardControl sessionStart tick=%1ms enc=%2ms raw2mPerMin=%3 chPerBoard=%4")
             .arg(m_valveTickIntervalMs)
             .arg(m_encoderRequestIntervalMs)
             .arg(m_encoderRawToMPerMin)
             .arg(m_channelsPerBoard));
}

void boardControl::onSessionStop()
{
    m_sessionActive = false;
    if (m_valveTick) m_valveTick->stop();
    // 强制关闭所有已开未关的阀,避免漏卡关阀。
    // 与 onValveTick 同口径走 0x04 单帧:把所有"已开未关"的通道合并成一个
    // 全局位图,一帧 close 帧发出去,避免多个 0x02 帧串行又踩协议帧间隔。
    QByteArray forceCloseBitmap(11, '\0');
    bool hasClose = false;
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
        for (auto& slot : it.value()) {
            if (slot.sentOpen && !slot.sentClose) {
                for (int bp = 0; bp < m_channelsPerBoard; ++bp) {
                    if (slot.pulse.channelMask & (quint16(1u) << bp)) {
                        setBitInBitmap(forceCloseBitmap, slot.pulse.boardId, bp,
                                       m_channelsPerBoard);
                        hasClose = true;
                    }
                }
                slot.sentClose = true;
            }
        }
    }
    if (hasClose) {
        writeFrame(buildMultiBoardFrame(forceCloseBitmap, /*action=close*/ 0x00));
    }
    m_pending.clear();
}

void boardControl::onEnqueuePulses(const QVector<ValvePulse>& pulses, int trackId)
{
    if (!m_sessionActive) return;

    // [TIMING] P0 boardThread 真正收到 enqueuePulses 这一刻 — 与 dispatcher
    // "disp emit enqueue" 配对,量出"⑥dispatcher→board queue 段"。如果这段
    // 长尾大,大概率是 boardThread 被 onEncoderTick (持 busMutex 50ms) 卡住。
    const qint64 tNowBoardRecv = pipeline::nowMs();
    LOG_INFO(QString("[TIMING] board recv enqueue tNow=%1 trackId=%2 nPulses=%3 firstTOpen=%4")
             .arg(tNowBoardRecv).arg(trackId).arg(pulses.size())
             .arg(pulses.isEmpty() ? -1 : pulses.first().tOpenMs));

    // 速度突变重算时 Dispatcher 顺序 emit cancelPulses + enqueuePulses。
    // onCancelPulses 已经把"已开未关"slot 保留下来了,这里必须把它们
    // 拼接到新 slot 的前面,**不能直接覆盖** —— 否则旧阀失去 close 责任,
    // 物理阀长开到 sessionStop 才被强制关。
    QVector<PulseSlot> pulseSlots;
    auto it = m_pending.find(trackId);
    if (it != m_pending.end()) {
        for (const auto& slot : it.value()) {
            if (slot.sentOpen && !slot.sentClose) {
                pulseSlots.push_back(slot);
            }
        }
    }
    pulseSlots.reserve(pulseSlots.size() + pulses.size());
    for (const auto& p : pulses) {
        pulseSlots.push_back({p, false, false});
    }
    m_pending[trackId] = std::move(pulseSlots);
}

void boardControl::onCancelPulses(int trackId)
{
    auto it = m_pending.find(trackId);
    if (it == m_pending.end()) return;
    // 保留已发 open 未发 close 的,避免漏关;剩余未 open 的丢弃。
    QVector<PulseSlot> keep;
    for (const auto& slot : it.value()) {
        if (slot.sentOpen && !slot.sentClose) {
            keep.push_back(slot);
        }
    }
    if (keep.isEmpty()) {
        m_pending.erase(it);
    } else {
        it.value() = std::move(keep);
    }
}

// ============================================================================
// Tick 处理
// ============================================================================
void boardControl::onValveTick()
{

    if (!m_sessionActive) return;
    const qint64 now = pipeline::nowMs();

    // 1) 纯计算阶段:扫 m_pending,标 sentOpen/sentClose,累计本拍要发的全局位图。
    //    跨多 track、多板的"同拍要开"通道全部合并 — 物理触发因此真正同步。
    TickAction actions = computeTickActions(now);

    // 2) 写帧阶段:事务级独占,期间编码器查询不能进入。一拍最多两帧
    //    (一帧 open + 一帧 close),writeFrameLocked 保证帧间隔 ≥10ms。
    if (!actions.openBitmap11.isEmpty() || !actions.closeBitmap11.isEmpty()) {
        // [TIMING] P0 抓住"尝试发帧前"和"实际发完帧"两个时刻,差值就是
        // bus_mutex 抢锁 + frame gap + RS485 + tcdrain 的总和。如果 dt 远大于
        // (10ms gap + 2ms drain) ≈ 12ms,说明撞编码器 readFrame 卡了几十毫秒。
        const qint64 tBeforeWrite = pipeline::nowMs();
        QMutexLocker locker(&m_busMutex);
        const qint64 tLockAcquired = pipeline::nowMs();
        if (!actions.openBitmap11.isEmpty()) {
            bool testT = writeFrameLocked(buildMultiBoardFrame(actions.openBitmap11, /*action=open*/ 0x01));
            const qint64 tOpenWritten = pipeline::nowMs();
            LOG_INFO(QString("[TIMING] valve OPEN written tNow=%1 dt_lock=%2 dt_write=%3 "
                             "minPlannedTOpen=%4 dt_from_plan=%5 nSlotsOpened=%6")
                     .arg(tOpenWritten)
                     .arg(tLockAcquired - tBeforeWrite)
                     .arg(tOpenWritten - tLockAcquired)
                     .arg(actions.minPlannedTOpenMs)
                     .arg(actions.minPlannedTOpenMs >= 0
                          ? (tOpenWritten - actions.minPlannedTOpenMs) : -1)
                     .arg(actions.nOpenedThisTick));
        }
        if (!actions.closeBitmap11.isEmpty()) {
            writeFrameLocked(buildMultiBoardFrame(actions.closeBitmap11, /*action=close*/ 0x00));
            const qint64 tCloseWritten = pipeline::nowMs();
            LOG_INFO(QString("[TIMING] valve CLOSE written tNow=%1 minPlannedTClose=%2 "
                             "dt_from_plan=%3 nSlotsClosed=%4")
                     .arg(tCloseWritten)
                     .arg(actions.minPlannedTCloseMs)
                     .arg(actions.minPlannedTCloseMs >= 0
                          ? (tCloseWritten - actions.minPlannedTCloseMs) : -1)
                     .arg(actions.nClosedThisTick));
        }
    }

    // 3) B3:写帧之后 emit pulsesCompleted。**写帧失败也照样 emit** — slot 已经
    //    被标 sentClose 并从 m_pending 移除,Dispatcher 那边也应该同步移除避免
    //    长期累积。串口故障是另一条告警路径(errorOccured)。
    //    放在 locker 释放之后 emit,避免任何潜在的重入路径竞争。
    for (int trackId : actions.completedTrackIds) {
        emit pulsesCompleted(trackId);
    }
}

void boardControl::onEncoderTick()
{
    // B6 阀控优先 — 编码器主动让位:若 kEncoderYieldWindowMs 内有 pulse 即将
    // 开 / 关阀,本轮编码器轮询直接 return。下一轮 m_encoderRequestIntervalMs
    // 后再试。
    //
    // 工程意义: requestEncoderSpeed 整段(写请求 + 读 50ms 等回包)持有 m_busMutex,
    // 期间到点的阀 tick 会被卡住、阀触发实际延迟最多 ~50ms 加协议帧间隔。
    // 在触发窗口附近放行编码器 = 牺牲喷阀准时性换速度数据时效;让位策略下,
    // 阀控始终拥有总线优先级。
    if (m_sessionActive && valveImminent(pipeline::nowMs(), kEncoderYieldWindowMs)) {
        return;
    }
    requestEncoderSpeed();
}

bool boardControl::valveImminent(qint64 now, qint64 windowMs) const
{
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        for (const auto& slot : it.value()) {
            if (!slot.sentOpen) {
                const qint64 dt = slot.pulse.tOpenMs - now;
                if (dt <= windowMs) return true;   // 含 dt < 0 已过期但还没发的
            }
            if (slot.sentOpen && !slot.sentClose) {
                const qint64 dt = slot.pulse.tCloseMs - now;
                if (dt <= windowMs) return true;
            }
        }
    }
    return false;
}

// ============================================================================
// 帧构造:0x04 全板批量(热路径 — 跨板同步触发)
// ============================================================================

// static
QByteArray boardControl::buildMultiBoardFrame(const QByteArray& channelBitmap11, quint8 action)
{
    Q_ASSERT(channelBitmap11.size() == 11);
    // 协议(docs/0x04.jpeg):
    //   AA 55 11 0E 04 [Byte1..Byte11 = 81-bit 通道位图] [Byte12 = action] CHECK 55 AA
    //   LEN     = 0x0E (1 cmd + 12 data + 1 check)
    //   action  = 0x01 开 / 0x00 关
    //   CHECK   = (0x11 + 0x0E + 0x04 + Byte1..Byte12) & 0xFF
    QByteArray frame;
    frame.reserve(20);
    frame.append(char(0xAA));
    frame.append(char(0x55));
    frame.append(char(0x11));
    frame.append(char(0x0E));
    frame.append(char(0x04));
    frame.append(channelBitmap11);             // Byte1..Byte11
    frame.append(char(action));                // Byte12

    quint8 sum = 0x11 + 0x0E + 0x04;
    for (char c : channelBitmap11) sum += static_cast<quint8>(c);
    sum += action;
    frame.append(char(sum & 0xFF));

    frame.append(char(0x55));
    frame.append(char(0xAA));
    return frame;
}

// static
void boardControl::setBitInBitmap(QByteArray& bitmap11, int boardId,
                                  int bitPosInBoard, int channelsPerBoard)
{
    if (bitmap11.size() != 11) return;
    if (boardId < 1) return;
    if (bitPosInBoard < 0 || bitPosInBoard >= channelsPerBoard) return;
    // 全局通道索引(0-based): board1 占 0..8、board2 占 9..17、...
    const int globalIdx = (boardId - 1) * channelsPerBoard + bitPosInBoard;
    if (globalIdx < 0 || globalIdx >= 11 * 8) return;   // 88 bit 容量
    const int byteIdx = globalIdx / 8;
    const int bitIdx  = globalIdx % 8;
    bitmap11[byteIdx] = static_cast<char>(
        static_cast<quint8>(bitmap11[byteIdx]) | static_cast<quint8>(1u << bitIdx));
}

boardControl::TickAction boardControl::computeTickActions(qint64 now)
{
    QByteArray openBitmap(11, '\0');
    QByteArray closeBitmap(11, '\0');
    bool hasOpen  = false;
    bool hasClose = false;

    auto folddirToBitmap = [&](QByteArray& bitmap, const ValvePulse& p) {
        // ValvePulse.channelMask bit0..bit8 = 板内通道 1..9。
        for (int bp = 0; bp < m_channelsPerBoard; ++bp) {
            if (p.channelMask & (quint16(1u) << bp)) {
                setBitInBitmap(bitmap, p.boardId, bp, m_channelsPerBoard);
            }
        }
    };

    TickAction result;

    auto it = m_pending.begin();
    while (it != m_pending.end()) {
        auto& pulseSlots = it.value();
        bool allClosed = true;
        for (auto& slot : pulseSlots) {
            if (!slot.sentOpen && slot.pulse.tOpenMs <= now) {
                folddirToBitmap(openBitmap, slot.pulse);
                slot.sentOpen = true;
                hasOpen = true;
                // [TIMING] P0 记录本拍最早应被点燃的 tOpenMs(取最小值)。
                if (result.minPlannedTOpenMs < 0 ||
                    slot.pulse.tOpenMs < result.minPlannedTOpenMs) {
                    result.minPlannedTOpenMs = slot.pulse.tOpenMs;
                }
                result.nOpenedThisTick++;
            }
            if (slot.sentOpen && !slot.sentClose && slot.pulse.tCloseMs <= now) {
                folddirToBitmap(closeBitmap, slot.pulse);
                slot.sentClose = true;
                hasClose = true;
                if (result.minPlannedTCloseMs < 0 ||
                    slot.pulse.tCloseMs < result.minPlannedTCloseMs) {
                    result.minPlannedTCloseMs = slot.pulse.tCloseMs;
                }
                result.nClosedThisTick++;
            }
            if (!slot.sentClose) allClosed = false;
        }
        if (allClosed) {
            // B3:记录本拍走完的 trackId,onValveTick 在写帧之后 emit
            // pulsesCompleted,让 Dispatcher 同步释放 SortTask 持有的 cv::Mat。
            result.completedTrackIds.push_back(it.key());
            it = m_pending.erase(it);
        } else {
            ++it;
        }
    }

    if (hasOpen)  result.openBitmap11  = openBitmap;
    if (hasClose) result.closeBitmap11 = closeBitmap;
    return result;
}

// ============================================================================
// 帧构造:阀脉冲(旧 0x02 单板路径,保留供 legacy / 测试回归用)
// ============================================================================
QByteArray boardControl::buildPulseOpenFrame(const ValvePulse& p)
{
    // 协议(《青绿项目通讯_260211.xlsx》§功能码 0x02):
    //   控制指令 2 字节,大端模式
    //     b8 = 高字节: bit0 = 通道 9
    //     b9 = 低字节: bit0..bit7 = 通道 1..8
    //   官方示例:板 3 通道 1+3+5 全开 → 数据域 03 03 00 15(b6 b7 b8 b9)
    //   p.channelMask 编码与 master 一致:bit0..bit7 = 通道 1..8、bit8 = 通道 9。
    const quint16 mask    = p.channelMask;
    const quint8  b8      = (quint8)((mask >> 8) & 0xFF);   // 高字节(通道 9)
    const quint8  b9      = (quint8)(mask & 0xFF);          // 低字节(通道 1..8)
    const quint8  bitCnt  = countBits(b8) + countBits(b9);
    return buildBatchFrameCore(p.boardId, bitCnt, b8, b9);
}

QByteArray boardControl::buildPulseCloseFrame(const ValvePulse& p)
{
    // 关阀:b7 固定 0x09(协议约定),b8/b9 全 0
    return buildBatchFrameCore(p.boardId, 0x09, 0x00, 0x00);
}

// ============================================================================
// 帧构造:legacy single/batch
// ============================================================================
QByteArray boardControl::buildControlFrame(const QByteArray& field)
{
    QByteArray frame;
    frame.append(char(0xAA));
    frame.append(char(0x55));
    frame.append(char(0x11));
    frame.append(char(0x05));
    frame.append(char(0x01));
    frame.append(field);

    quint8 sum = 0x11 + 0x05 + 0x01
               + static_cast<quint8>(field[0])
               + static_cast<quint8>(field[1])
               + static_cast<quint8>(field[2]);
    frame.append(char(sum & 0xFF));
    frame.append(char(0x55));
    frame.append(char(0xAA));
    return frame;
}

QByteArray boardControl::buildBatchOpenFrame(const QByteArray& field)
{
    const quint8 b6 = static_cast<quint8>(field[0]);
    const quint8 b8 = static_cast<quint8>(field[1]);
    const quint8 b9 = static_cast<quint8>(field[2]);
    const quint8 bitCnt = countBits(b8) + countBits(b9);
    return buildBatchFrameCore(b6, bitCnt, b8, b9);
}

QByteArray boardControl::buildBatchCloseFrame(const QByteArray& field)
{
    const quint8 b6 = static_cast<quint8>(field[0]);
    return buildBatchFrameCore(b6, 0x09, 0x00, 0x00);
}

QByteArray boardControl::buildBatchFrameCore(quint8 b6, quint8 b7, quint8 b8, quint8 b9)
{
    QByteArray frame;
    frame.append(char(0xAA));
    frame.append(char(0x55));
    frame.append(char(0x11));
    frame.append(char(0x06));
    frame.append(char(0x02));
    frame.append(char(b6));
    frame.append(char(b7));
    frame.append(char(b8));
    frame.append(char(b9));
    const quint8 sum = 0x11 + 0x06 + 0x02 + b6 + b7 + b8 + b9;
    frame.append(char(sum & 0xFF));
    frame.append(char(0x55));
    frame.append(char(0xAA));

    QString timeStr =
        QDateTime::currentDateTime()
        .toString("yyyy-MM-dd hh:mm:ss.zzz");

    QString logStr =
        QString("[%1] %2")
            .arg(timeStr)
            .arg(QString(frame.toHex(' ').toUpper()));

    LOG_INFO(logStr);


    return frame;
}

quint8 boardControl::countBits(quint8 v)
{
    quint8 cnt = 0;
    while (v) { cnt += (v & 1); v >>= 1; }
    return cnt;
}

// ============================================================================
// Legacy 单板/批量控制(UI Action 菜单触发)
// ============================================================================
void boardControl::singleBoardControl(QString order)
{
    QByteArray field = QByteArray::fromHex(order.toLatin1());
    if (field.size() != 3) {
        LOG_ERROR(QString("singleBoardControl format error: %1").arg(order));
        return;
    }
    writeFrame(buildControlFrame(field));

    // 50ms 后手动发关阀帧。原实现用 QThread::msleep 阻塞线程,现改为 QTimer 单触。
    QByteArray closeField = field;
    closeField[2] = 0x00;
    QTimer::singleShot(50, this, [this, closeField]() {
        writeFrame(buildControlFrame(closeField));
    });
}

void boardControl::batchBoardControl(QString order)
{
    QByteArray field = QByteArray::fromHex(order.toLatin1());
    if (field.size() != 3) {
        LOG_ERROR(QString("batchBoardControl format error: %1").arg(order));
        return;
    }
    writeFrame(buildBatchOpenFrame(field));
    QTimer::singleShot(50, this, [this, field]() {
        writeFrame(buildBatchCloseFrame(field));
    });
}

// ============================================================================
// 编码器请求
// ============================================================================
void boardControl::requestEncoderSpeed()
{
    static const QByteArray kEncReq =
        QByteArray::fromHex("AA 55 11 03 03 0A 21 55 AA");
    auto recordFailure = [this](const QString& reason) {
        ++m_encoderConsecutiveFailures;
        SpeedSample s;
        s.tMs = pipeline::nowMs();
        s.valid = false;
        emit speedSample(s);
        if (m_encoderConsecutiveFailures == kEncoderWarnFailureThreshold) {
            emit errorOccured(
                QString("encoder read invalid for %1 consecutive polls, using nominal speed fallback: %2")
                    .arg(m_encoderConsecutiveFailures)
                    .arg(reason));
        }
    };

    QByteArray rx;
    {
        // 事务级独占:整段(写请求 + 读回包)一并持锁,期间阀控写帧必须等。
        // 这样 RS485 总线上不会出现"编码器请求帧 + 阀控帧 + 编码器回包帧"交叠的局面。
        QMutexLocker locker(&m_busMutex);

        if (!writeFrameLocked(kEncReq)) {
            // 锁释放后再 emit,避免槽函数同步路径上回调 boardControl 死锁。
            locker.unlock();
            recordFailure(QStringLiteral("write failed"));
            return;
        }

        if (!readFrame(rx, 50)) {
            locker.unlock();
            recordFailure(QStringLiteral("read timeout"));
            return;
        }
    }

    emit encoderSpeedReceived(rx);

    // ---- PR3:解析为 SpeedSample ----
    if (rx.size() < 8) {
        recordFailure(QStringLiteral("short frame"));
        return;
    }

    // 协议(master 实测口径): 第 6、7 字节为 u16 big-endian 的"转速代理",
    //   rotation      = (rx[6] << 8) | rx[7];
    //   speed(m/min) = rotation * encoderRawToMPerMin;   // 默认 0.5364(M4 实测对齐)
    //   speed(m/s)   = speed(m/min) / 60;
    //   speed(mm/ms) = speed(m/s)   // 数值相等
    // 因此 raw 既不是累计脉冲,也不是窗口增量脉冲,不需要差分或除以采样窗口。
    // 若后续硬件确认其实是累计脉冲,再改此段为 (raw - lastRaw)/(tNow - lastTMs) 口径。
    const quint16 raw =
        (static_cast<quint8>(rx[6]) << 8) |
         static_cast<quint8>(rx[7]);
    const qint64 tNow = pipeline::nowMs();

    SpeedSample s;
    s.tMs           = tNow;
    s.valid         = true;
    const float mPerMin = raw * m_encoderRawToMPerMin;
    s.speedMmPerMs  = mPerMin / 60.0f;
    m_encoderConsecutiveFailures = 0;

    // [TIMING] P2 编码器解析后的所有中间量,后续脚本可绘出:
    //   - raw 与 mPerMin 的对应关系是否符合 encoderRawToMPerMin 系数
    //   - 稳态下读数是否抖动(应该 < 1%)
    //   - 加减速段的曲线
    LOG_INFO(QString("[TIMING] enc parsed tNow=%1 raw=%2 mPerMin=%3 mmPerMs=%4")
             .arg(tNow).arg(raw)
             .arg(mPerMin, 0, 'f', 3)
             .arg(s.speedMmPerMs, 0, 'f', 4));

    // [TIMING] P3 emit 之前打,与 tracker / dispatcher 的 "recv speed" 配对,
    // 量出广播路径上两端 m_lastSpeed 的相位差。
    LOG_INFO(QString("[TIMING] speedSample emit tNow=%1 v=%2")
             .arg(pipeline::nowMs()).arg(s.speedMmPerMs, 0, 'f', 4));

    emit speedSample(s);
}

void boardControl::stopWork()
{
    closeSerial();
}
