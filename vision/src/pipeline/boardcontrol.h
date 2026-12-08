#ifndef BOARDCONTROL_H
#define BOARDCONTROL_H

// ============================================================================
// boardControl(兼 BoardWorker,见 docs/design.md §3.4)
//
// 职责:
//   1. 打开 /dev/ttyUSB0(失败尝试 /dev/ttyUSB1),115200 8N1,RS485 单线总线
//   2. 周期性发编码器请求帧并解析返回,以 SpeedSample 上报(PR3 新增)
//   3. 接收 Dispatcher 下发的 ValvePulse 时间轴,5 ms 轮询按 tOpenMs/tCloseMs
//      触发开/关阀帧 — 多板汇合后用 **0x04 全板批量帧**一次下发(PR-bus-prio)
//   4. 保留原 singleBoardControl/batchBoardControl 两条 legacy 通道供 Qt Action
//      菜单触发(走 0x01/0x02),但它们经由同一把 m_busMutex。
//
// 并发/时序保证(PR-bus-prio):
//   - **总线事务级独占**: m_busMutex 在"写请求 + 读回包"或"写一拍 open 帧 +
//     写一拍 close 帧"整段持锁,粒度 = 事务,不再是单帧。
//   - **协议 §5 帧间隔强制**: writeFrameLocked 在写每帧前等到距上次写 ≥10 ms。
//   - **编码器主动让位**: onEncoderTick 触发时若 m_pending 中有未来
//     kEncoderYieldWindowMs(默认 100ms) 内即将触发的 pulse,本轮编码器轮询
//     直接 return — 阀控对总线拥有硬优先级。
//   - 阀脉冲和编码器请求在同一 QThread 事件循环中串行执行,QTimer 即可。
// ============================================================================

#include <QByteArray>
#include <QMap>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QTimer>
#include <QVector>

#include "pipeline/pipeline_types.h"
#include "config/runtime_config.h"

class boardControl : public QObject
{
    Q_OBJECT
public:
    explicit boardControl(QObject *parent = nullptr);
    ~boardControl() override;

public slots:
    // 构造后、线程 started 时调用;打开串口并启动 encoderTick。
    void initSerial();

    // ---- 新管道接口(PR3) ----
    void onSessionStart(const RuntimeConfig& cfg);
    void onSessionStop();
    void onEnqueuePulses(const QVector<ValvePulse>& pulses, int trackId);
    void onCancelPulses(int trackId);

    // ---- Legacy(PR5 再决定去留) ----
    void singleBoardControl(QString order);
    void batchBoardControl(QString order);
    void requestEncoderSpeed();
    void stopWork();

signals:
    // Raw 帧(保留给 MainWindow::onEncoderSpeed 旧路径)。
    void encoderSpeedReceived(QByteArray frame);
    // PR3 新增:解析后的速度样本,供 Tracker / Dispatcher 使用。
    void speedSample(const SpeedSample& s);
    void errorOccured(QString msg);
    // B3 修复:某 trackId 的全部 pulse 都已发完(open + close 都已成功投递),
    // 通知 Dispatcher 把对应 m_pending 条目释放,避免 SortTask(含 cv::Mat
    // mask 引用)在 Dispatcher 侧单调累积。
    // 注:仅"自然走完"会 emit;onCancelPulses 路径不 emit(Dispatcher 自己
    // 触发 cancel 的场景,它已经知道这条 trackId 的状态)。
    void pulsesCompleted(int trackId);

private slots:
    // 阀轮询。pipeline.tick_interval_ms 缺省 5 ms。
    void onValveTick();
    // 编码器轮询。belt.encoder_request_interval_ms 缺省 500 ms。
    void onEncoderTick();

private:
    static int count;
    // ---- 串口底层 ----
    bool openSerial();
    void closeSerial();
    // 公共入口:自动加锁、自动等帧间隔、写完即释放。供 onValveTick / legacy 调用。
    bool writeFrame(const QByteArray& frame);
    // 已持有 m_busMutex 的调用者使用,事务内部连发多帧时用此函数;
    // 内部:先等满 ≥kFrameGapMs 的帧间隔(协议 §5),再 ::write + tcdrain,
    //       更新 m_lastTxMs。注意:这是普通成员函数、不再获取互斥锁,
    //       调用前必须确保 m_busMutex 已经被外层 QMutexLocker 持有。
    bool writeFrameLocked(const QByteArray& frame);
    // 读编码器响应。不获取互斥锁(由外层 requestEncoderSpeed 持有)。
    bool readFrame(QByteArray& frame, int timeoutMs);

    // ---- 帧构造 ----
    QByteArray buildControlFrame(const QByteArray& field);
    QByteArray buildBatchOpenFrame(const QByteArray& field);
    QByteArray buildBatchCloseFrame(const QByteArray& field);
    QByteArray buildBatchFrameCore(quint8 b6, quint8 b7, quint8 b8, quint8 b9);
    static quint8 countBits(quint8 v);

    // 0x04 全板批量帧 — 跨板同步触发的核心通道(docs/0x04.jpeg)。
    //   帧: AA 55 11 0E 04 [Byte1..Byte11 = 81-bit 通道位图] [Byte12 = action] CHECK 55 AA
    //   channelBitmap11: 长度 11 字节;全局通道索引 N (1-based) → byte=(N-1)/8, bit=(N-1)%8
    //   action: 0x01 = 开,0x00 = 关
    //   CHECK = (slave + LEN + CMD + Byte1..Byte11 + Byte12) & 0xFF
    static QByteArray buildMultiBoardFrame(const QByteArray& channelBitmap11, quint8 action);

    // 把 (boardId 1-based, bitPosInBoard 0..channelsPerBoard-1) 置位到 bitmap11。
    // 越界(boardId<1、bitPos 越界、globalIdx >= 88) 静默丢弃。
    static void setBitInBitmap(QByteArray& bitmap11, int boardId, int bitPosInBoard,
                               int channelsPerBoard);

    // ---- Valve pulse 轨道内部记录 ----
    struct PulseSlot {
        ValvePulse pulse;
        bool       sentOpen  = false;
        bool       sentClose = false;
    };

    // 本拍要发的开 / 关阀全局位图(若该方向无动作则对应字段为空)。
    struct TickAction {
        QByteArray openBitmap11;
        QByteArray closeBitmap11;
        // 本拍因全部 slot 都已 sentClose 而被从 m_pending 移除的 trackId 列表。
        // onValveTick 在写帧之后据此 emit pulsesCompleted(),让 Dispatcher 同步
        // 释放对应 SortTask(B3)。
        QVector<int> completedTrackIds;
        // [TIMING] P0 给 onValveTick 的诊断日志用 —— 本拍点燃的 slot 中
        // tOpenMs / tCloseMs 的最小值(代表"最早应当发出但落到本拍的那条"),
        // 以及本拍总共开 / 关了多少个 slot。-1 表示本拍没有 open/close。
        qint64 minPlannedTOpenMs  = -1;
        qint64 minPlannedTCloseMs = -1;
        int    nOpenedThisTick    = 0;
        int    nClosedThisTick    = 0;
    };

    // 扫 m_pending,把到点的 slot 标 sentOpen / sentClose,同时累计全局位图返回。
    // 单次 tick 至多产生 1 帧 0x04 open + 1 帧 0x04 close。
    // 纯计算 + 状态机推进,不做串口写,便于单测。
    TickAction computeTickActions(qint64 now);

    // 编码器让位判定:m_pending 中是否存在 windowMs 内即将开 / 关的 slot。
    bool valveImminent(qint64 now, qint64 windowMs) const;

    // 协议 §5 帧间隔等待计算的纯函数,供测试与 writeFrameLocked 共用。
    // 若 lastTxMs<=0(从未发送过) 或 now-lastTxMs >= gapMs,返回 0(无需等待);
    // 否则返回剩余需 sleep 的 ms 数。
    static qint64 computeFrameGapWaitMs(qint64 lastTxMs, qint64 now, int gapMs);

    // 兼容旧路径,保留 0x02 单板 pulse 构造(目前热路径已不调用,仅留作测试 /
    // 未来回退备用)。
    QByteArray buildPulseOpenFrame(const ValvePulse& p);
    QByteArray buildPulseCloseFrame(const ValvePulse& p);

    // ---- 成员 ----
    QMutex                           m_busMutex;      // 保护所有串口读写(事务级)
    QByteArray                       m_rxBuffer;
    int                              m_fd = -1;
    QString                          m_dev = "/dev/ttyUSB0";
    bool                             m_sessionActive = false;

    QTimer*                          m_valveTick   = nullptr; // 5 ms 默认
    QTimer*                          m_encoderTick = nullptr; // 500 ms 默认

    // trackId -> 按 tOpenMs 升序的脉冲列表
    QMap<int, QVector<PulseSlot>>    m_pending;

    // 从 cfg 缓存的运行期参数
    int     m_valveTickIntervalMs       = 5;
    int     m_encoderRequestIntervalMs  = 500;
    int     m_channelsPerBoard          = 9;   // 0x04 全局通道编址用
    // raw * encoderRawToMPerMin = m/min;无需差分 / 窗口除法。
    // 默认 0.5364(M4 实测对齐,详见 runtime_config.h 注释)。
    float   m_encoderRawToMPerMin       = 0.5364f;
    int     m_encoderConsecutiveFailures = 0;

    // 协议 §5: 相邻发送帧最小间隔(ms)。writeFrameLocked 强制满足。
    static constexpr int kFrameGapMs            = 10;
    // 编码器让位窗口(ms):窗口内有 pulse 待发时,本轮编码器轮询跳过。
    static constexpr qint64 kEncoderYieldWindowMs = 100;
    // 上一次 ::write 完成的 pipeline::nowMs。0 表示从未发送过。
    qint64                           m_lastTxMs = 0;
};

#endif // BOARDCONTROL_H
