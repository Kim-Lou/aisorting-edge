// boardControl 单元测试
//
// 不真正打开串口(测试主机无 /dev/ttyUSB*),只验证帧构造的协议正确性以及
// 状态机的行为。协议来源:
//   * 0x02 子板批量      —《青绿项目通讯_260211.xlsx》§功能码 0x02
//   * 0x04 全板批量      — docs/0x04.jpeg(补充规约,master 已实现)
//   * 0x05 编码器累计脉冲 — docs/0x05.jpeg
//   * 帧间隔 ≥10ms / 和校验 / 大端等基本约定 — xlsx §基本参数 / §帧结构

// 必须**先**把会被 boardcontrol.h 间接拉入的标准库 / OpenCV 头先 include 一次,
// 让其中 private / protected 修饰符正常解析、固化访问控制。否则下面
// `#define private public` 会污染 std::stringstream 等的内部 private 字段,
// gcc 报 "redeclared with different access"。
#include <QtTest/QtTest>
#include <QByteArray>
#include <QElapsedTimer>
#include <opencv2/core.hpp>

#define private public
#define protected public
#include "pipeline/boardcontrol.h"
#undef private
#undef protected

#include "pipeline/pipeline_clock.h"

namespace {

QByteArray buildOpenFrame(boardControl& bc, quint8 boardId, quint16 mask)
{
    ValvePulse p;
    p.boardId     = boardId;
    p.channelMask = mask;
    p.tOpenMs     = 0;
    p.tCloseMs    = 0;
    return bc.buildPulseOpenFrame(p);
}

// 把 boardControl 的 PulseSlot 简短追加到 m_pending,方便构造测试场景。
void pushSlot(boardControl& bc, int trackId, quint8 boardId, quint16 mask,
              qint64 tOpen, qint64 tClose,
              bool sentOpen = false, bool sentClose = false)
{
    boardControl::PulseSlot s;
    s.sentOpen          = sentOpen;
    s.sentClose         = sentClose;
    s.pulse.boardId     = boardId;
    s.pulse.channelMask = mask;
    s.pulse.tOpenMs     = tOpen;
    s.pulse.tCloseMs    = tClose;
    bc.m_pending[trackId].push_back(s);
}

}  // namespace

class BoardControlTest : public QObject
{
    Q_OBJECT
private slots:
    // ---- 0x02 帧(legacy / 回归备用) ----
    void buildPulseOpenFrame_matchesProtocolSpec_singleChannel1();
    void buildPulseOpenFrame_matchesProtocolSpec_singleChannel9();
    void buildPulseOpenFrame_matchesProtocolSpec_officialExample135();
    void buildPulseOpenFrame_byteCountAndChecksum();
    void buildPulseCloseFrame_matchesProtocolSpec();

    // ---- B3 enqueue 已开未关 slot 保留 ----
    void onEnqueuePulses_preservesAlreadyOpenSlots_onSpeedRecompute();
    void onEnqueuePulses_overwritesIfNoOpenInFlight();

    // ---- 0x04 帧(主路径) ----
    void buildMultiBoardFrame_matchesDocExample_openCh8910and11();
    void buildMultiBoardFrame_closeAction_recomputesChecksum();
    void buildMultiBoardFrame_channel81_lastBitInByte11();
    void setBitInBitmap_globalIndexFormula_board2Ch1and2();
    void setBitInBitmap_outOfRangeIsNoop();

    // ---- 跨板合并 / tick 状态机 ----
    void computeTickActions_mergesCrossBoardOpensIntoSingleBitmap();
    void computeTickActions_pendingFinishedOnceAllClosed();
    void computeTickActions_reportsCompletedTrackIds();
    void onSessionStop_forceClosesOpenSlotsViaSingleFrame();

    // ---- 协议 §5 帧间隔 ----
    void computeFrameGapWaitMs_firstFrameNoWait();
    void computeFrameGapWaitMs_withinGapReturnsRemaining();
    void computeFrameGapWaitMs_beyondGapReturnsZero();

    // ---- 编码器让位 ----
    void valveImminent_returnsTrueWhenOpenWithinWindow();
    void valveImminent_returnsTrueWhenCloseWithinWindow();
    void valveImminent_returnsFalseOutsideWindow();
    void valveImminent_returnsFalseForFullyClosedSlots();
};

// --- B2 协议字节序 -----------------------------------------------------------
// 协议(§功能码 0x02):
//   完整帧 = AA 55 · 11 · 06 · 02 · b6 b7 b8 b9 · CHECK · 55 AA  (12 字节)
//   控制指令 2 字节大端:b8 = 高字节(bit0=通道9), b9 = 低字节(bit0..bit7=通道1..8)
//   CHECK = (0x11 + 0x06 + 0x02 + b6 + b7 + b8 + b9) & 0xFF

void BoardControlTest::buildPulseOpenFrame_matchesProtocolSpec_singleChannel1()
{
    boardControl bc;
    // 板 1, 通道 1 单开:channelMask = 1u<<0 = 0x0001
    //   预期数据域 = b6=01 b7=01 b8=00 b9=01
    //   CHECK = 0x11+0x06+0x02+0x01+0x01+0x00+0x01 = 0x1C
    const QByteArray frame = buildOpenFrame(bc, /*boardId*/1, /*mask*/0x0001);
    const QByteArray hex   = frame.toHex(' ').toUpper();
    QCOMPARE(hex, QByteArray("AA 55 11 06 02 01 01 00 01 1C 55 AA"));
}

void BoardControlTest::buildPulseOpenFrame_matchesProtocolSpec_singleChannel9()
{
    boardControl bc;
    // 板 1, 通道 9 单开:channelMask = 1u<<8 = 0x0100
    //   预期数据域 = b6=01 b7=01 b8=01 b9=00
    //   CHECK = 0x11+0x06+0x02+0x01+0x01+0x01+0x00 = 0x1C
    const QByteArray frame = buildOpenFrame(bc, /*boardId*/1, /*mask*/0x0100);
    const QByteArray hex   = frame.toHex(' ').toUpper();
    QCOMPARE(hex, QByteArray("AA 55 11 06 02 01 01 01 00 1C 55 AA"));
}

void BoardControlTest::buildPulseOpenFrame_matchesProtocolSpec_officialExample135()
{
    boardControl bc;
    // 协议官方示例:控制 3 号子板的 1、3、5 号通道全部打开
    //   完整帧 = AA 55 11 06 02 03 03 00 15 34 55 AA
    // channelMask = (1<<0) | (1<<2) | (1<<4) = 0x0015
    const QByteArray frame = buildOpenFrame(bc, /*boardId*/3, /*mask*/0x0015);
    const QByteArray hex   = frame.toHex(' ').toUpper();
    QCOMPARE(hex, QByteArray("AA 55 11 06 02 03 03 00 15 34 55 AA"));
}

void BoardControlTest::buildPulseOpenFrame_byteCountAndChecksum()
{
    boardControl bc;
    // 板 5, 通道 1+9 同时开:channelMask = 0x0101,b7 应为 2(bitCount=2)
    //   预期数据域 = b6=05 b7=02 b8=01 b9=01
    //   CHECK = 0x11+0x06+0x02+0x05+0x02+0x01+0x01 = 0x22
    const QByteArray frame = buildOpenFrame(bc, /*boardId*/5, /*mask*/0x0101);
    QCOMPARE(static_cast<quint8>(frame.at(6)), quint8(0x02)); // b7 = 通道数
    QCOMPARE(static_cast<quint8>(frame.at(7)), quint8(0x01)); // b8 = 高字节
    QCOMPARE(static_cast<quint8>(frame.at(8)), quint8(0x01)); // b9 = 低字节
    QCOMPARE(static_cast<quint8>(frame.at(9)), quint8(0x22)); // CHECK
}

void BoardControlTest::buildPulseCloseFrame_matchesProtocolSpec()
{
    boardControl bc;
    ValvePulse p;
    p.boardId     = 3;
    p.channelMask = 0x0015;  // 关阀帧不带 mask 信息,channelMask 仅做语义记录
    p.tOpenMs     = 0;
    p.tCloseMs    = 0;
    // 关阀帧:b6 = boardId, b7 = 0x09(协议固定), b8=b9=0x00
    //   CHECK = 0x11+0x06+0x02+0x03+0x09+0x00+0x00 = 0x25
    const QByteArray frame = bc.buildPulseCloseFrame(p);
    const QByteArray hex   = frame.toHex(' ').toUpper();
    QCOMPARE(hex, QByteArray("AA 55 11 06 02 03 09 00 00 25 55 AA"));
}

// --- B3 速度突变重算时不能丢失"已开未关" slot 的 close 责任 ---------------

void BoardControlTest::onEnqueuePulses_preservesAlreadyOpenSlots_onSpeedRecompute()
{
    boardControl bc;
    bc.m_sessionActive = true;

    // 现存一个 trackId=42 的 slot,旧 pulse 已发开阀 / 未发关阀(模拟阀正
    // 在喷气过程中)。
    boardControl::PulseSlot openSlot;
    openSlot.sentOpen          = true;
    openSlot.sentClose         = false;
    openSlot.pulse.boardId     = 4;
    openSlot.pulse.channelMask = 0x0001;
    openSlot.pulse.tOpenMs     = 1000;
    openSlot.pulse.tCloseMs    = 2000;
    bc.m_pending[42].push_back(openSlot);

    // 同时已发开 / 已发关的 slot — 不需要保留(已经全程结束)。
    boardControl::PulseSlot doneSlot;
    doneSlot.sentOpen          = true;
    doneSlot.sentClose         = true;
    doneSlot.pulse.boardId     = 4;
    doneSlot.pulse.channelMask = 0x0002;
    bc.m_pending[42].push_back(doneSlot);

    // 速度突变后 Dispatcher 重算的新 pulses(还未发开阀)。
    QVector<ValvePulse> newPulses;
    {
        ValvePulse np;
        np.boardId     = 4;
        np.channelMask = 0x0010;
        np.tOpenMs     = 2500;
        np.tCloseMs    = 3000;
        newPulses.push_back(np);
    }

    bc.onEnqueuePulses(newPulses, /*trackId*/42);

    // 期望:m_pending[42] 包含 2 条:旧的"已开未关"slot + 1 条新 slot。
    // "已开已关"的 doneSlot 已使命完成,可以被丢弃。
    // (注意:本地变量名不能起 'slots' — 与 Qt 宏冲突。)
    const auto& pulseSlots = bc.m_pending[42];
    QCOMPARE(pulseSlots.size(), 2);

    // 第一条应是被保留的旧 open 未 close slot,sentOpen 仍为 true。
    QCOMPARE(pulseSlots[0].sentOpen,   true);
    QCOMPARE(pulseSlots[0].sentClose,  false);
    QCOMPARE(int(pulseSlots[0].pulse.boardId),     4);
    QCOMPARE(int(pulseSlots[0].pulse.channelMask), 0x0001);
    QCOMPARE(pulseSlots[0].pulse.tCloseMs,         qint64(2000));

    // 第二条应是新 enqueue 的 pulse,初始 sentOpen=false。
    QCOMPARE(pulseSlots[1].sentOpen,   false);
    QCOMPARE(pulseSlots[1].sentClose,  false);
    QCOMPARE(int(pulseSlots[1].pulse.boardId),     4);
    QCOMPARE(int(pulseSlots[1].pulse.channelMask), 0x0010);
}

void BoardControlTest::onEnqueuePulses_overwritesIfNoOpenInFlight()
{
    boardControl bc;
    bc.m_sessionActive = true;

    // 没有任何"已开未关"slot — 全部已经结束 / 还没开。
    boardControl::PulseSlot doneSlot;
    doneSlot.sentOpen          = true;
    doneSlot.sentClose         = true;
    doneSlot.pulse.boardId     = 4;
    doneSlot.pulse.channelMask = 0x0001;
    bc.m_pending[42].push_back(doneSlot);

    QVector<ValvePulse> newPulses;
    {
        ValvePulse np;
        np.boardId     = 4;
        np.channelMask = 0x0008;
        np.tOpenMs     = 3000;
        np.tCloseMs    = 3500;
        newPulses.push_back(np);
    }

    bc.onEnqueuePulses(newPulses, 42);

    // 期望:旧"已结束"slot 被丢,只剩新 slot,sentOpen=false。
    const auto& pulseSlots = bc.m_pending[42];
    QCOMPARE(pulseSlots.size(), 1);
    QCOMPARE(pulseSlots[0].sentOpen,   false);
    QCOMPARE(int(pulseSlots[0].pulse.channelMask), 0x0008);
}

// =============================================================================
// 0x04 全板批量帧 — 协议字节级对照(docs/0x04.jpeg)
// =============================================================================

void BoardControlTest::buildMultiBoardFrame_matchesDocExample_openCh8910and11()
{
    // 协议文档示例:控制 1 号子板的 8、9 喷孔 + 2 号子板的 10、11 喷孔全部打开
    //   完整帧 = AA 55 11 0E 04 80 07 00 00 00 00 00 00 00 00 00 01 AB 55 AA
    //   通道 8  → Byte1 bit7 → 0x80
    //   通道 9  → Byte2 bit0 → 0x01
    //   通道 10 → Byte2 bit1 → 0x02
    //   通道 11 → Byte2 bit2 → 0x04
    //   Byte12 = 0x01(开)
    //   CHECK  = (0x11+0x0E+0x04+0x80+0x07+0x01)&0xFF = 0xAB
    QByteArray bitmap(11, '\0');
    bitmap[0] = char(0x80);
    bitmap[1] = char(0x07);

    const QByteArray frame = boardControl::buildMultiBoardFrame(bitmap, 0x01);
    const QByteArray hex   = frame.toHex(' ').toUpper();
    QCOMPARE(hex,
             QByteArray("AA 55 11 0E 04 80 07 00 00 00 00 00 00 00 00 00 01 AB 55 AA"));
    QCOMPARE(frame.size(), 20);
}

void BoardControlTest::buildMultiBoardFrame_closeAction_recomputesChecksum()
{
    // 同一组通道,但 Byte12 = 0x00(关) → CHECK 减 1 = 0xAA。
    QByteArray bitmap(11, '\0');
    bitmap[0] = char(0x80);
    bitmap[1] = char(0x07);

    const QByteArray frame = boardControl::buildMultiBoardFrame(bitmap, 0x00);
    QCOMPARE(static_cast<quint8>(frame.at(16)), quint8(0x00));   // Byte12
    QCOMPARE(static_cast<quint8>(frame.at(17)), quint8(0xAA));   // CHECK
    QCOMPARE(static_cast<quint8>(frame.at(4)),  quint8(0x04));   // CMD
    QCOMPARE(static_cast<quint8>(frame.at(3)),  quint8(0x0E));   // LEN
}

void BoardControlTest::buildMultiBoardFrame_channel81_lastBitInByte11()
{
    // 边界:全局通道 81 → globalIdx=80 → byte=10、bit=0 → Byte11=0x01。
    //   CHECK = (0x11+0x0E+0x04+0x01+0x01)&0xFF = 0x25
    QByteArray bitmap(11, '\0');
    bitmap[10] = char(0x01);

    const QByteArray frame = boardControl::buildMultiBoardFrame(bitmap, 0x01);
    const QByteArray hex   = frame.toHex(' ').toUpper();
    QCOMPARE(hex,
             QByteArray("AA 55 11 0E 04 00 00 00 00 00 00 00 00 00 00 01 01 25 55 AA"));
}

void BoardControlTest::setBitInBitmap_globalIndexFormula_board2Ch1and2()
{
    // 板 2 板内 bitPos 0 = 全局通道 10 → byte=1、bit=1 → Byte2 |= 0x02
    // 板 2 板内 bitPos 1 = 全局通道 11 → byte=1、bit=2 → Byte2 |= 0x04
    QByteArray bitmap(11, '\0');
    boardControl::setBitInBitmap(bitmap, /*boardId*/ 2, /*bitPos*/ 0, /*chPerBoard*/ 9);
    boardControl::setBitInBitmap(bitmap, /*boardId*/ 2, /*bitPos*/ 1, /*chPerBoard*/ 9);
    QCOMPARE(static_cast<quint8>(bitmap.at(1)), quint8(0x06));
    for (int i = 0; i < 11; ++i) {
        if (i == 1) continue;
        QCOMPARE(static_cast<quint8>(bitmap.at(i)), quint8(0x00));
    }
}

void BoardControlTest::setBitInBitmap_outOfRangeIsNoop()
{
    QByteArray bitmap(11, '\0');
    // boardId 0(协议从 1 起): no-op
    boardControl::setBitInBitmap(bitmap, 0, 0, 9);
    // bitPos < 0 / bitPos >= channelsPerBoard: no-op
    boardControl::setBitInBitmap(bitmap, 1, -1, 9);
    boardControl::setBitInBitmap(bitmap, 1, 9,  9);
    // globalIdx >= 88(假设 9 板 × 9 通道 = 81、第 10 板根本不存在,但若 cfg 越界
    // 给到 boardId=10 + bitPos=8 → globalIdx=89 越出 88-bit 容量):必须 no-op
    boardControl::setBitInBitmap(bitmap, 10, 8, 9);
    // bitmap 应仍然全 0
    for (int i = 0; i < 11; ++i) {
        QCOMPARE(static_cast<quint8>(bitmap.at(i)), quint8(0x00));
    }
}

// =============================================================================
// 跨板合并 / tick 状态机
// =============================================================================

void BoardControlTest::computeTickActions_mergesCrossBoardOpensIntoSingleBitmap()
{
    // 用户实机场景:A、B 两板的多通道,同一 tOpenMs。希望合并成一个全局位图,
    // 物理触发因此同步发生。
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;

    const qint64 tNow = 1000;
    // track 1: A 板(板 1)通道 1、2 → 板内 bitPos 0、1 → 全局通道 1、2
    pushSlot(bc, /*trackId*/ 1, /*boardId*/ 1,
             /*mask*/ (1u << 0) | (1u << 1),
             /*tOpen*/ tNow - 1, /*tClose*/ tNow + 50);
    // track 1: B 板(板 2)通道 3、4 → 板内 bitPos 2、3 → 全局通道 12、13
    pushSlot(bc, /*trackId*/ 1, /*boardId*/ 2,
             /*mask*/ (1u << 2) | (1u << 3),
             /*tOpen*/ tNow - 1, /*tClose*/ tNow + 50);

    const auto actions = bc.computeTickActions(tNow);

    // 期望:openBitmap11 同时包含全局通道 1、2、12、13 的位
    //   通道 1 → byte=0、bit=0 → 0x01
    //   通道 2 → byte=0、bit=1 → 0x02
    //   通道 12 → byte=1、bit=3 → 0x08
    //   通道 13 → byte=1、bit=4 → 0x10
    QVERIFY(!actions.openBitmap11.isEmpty());
    QCOMPARE(actions.openBitmap11.size(), 11);
    QCOMPARE(static_cast<quint8>(actions.openBitmap11.at(0)), quint8(0x03));
    QCOMPARE(static_cast<quint8>(actions.openBitmap11.at(1)), quint8(0x18));
    for (int i = 2; i < 11; ++i) {
        QCOMPARE(static_cast<quint8>(actions.openBitmap11.at(i)), quint8(0x00));
    }
    // 本拍只到 open 时刻、close 还在未来,closeBitmap11 应为空
    QVERIFY(actions.closeBitmap11.isEmpty());

    // slot 已标记 sentOpen,下一拍若再 compute 不应重发(全局位图清空)
    const auto actions2 = bc.computeTickActions(tNow);
    QVERIFY(actions2.openBitmap11.isEmpty());
    QVERIFY(actions2.closeBitmap11.isEmpty());
}

void BoardControlTest::computeTickActions_pendingFinishedOnceAllClosed()
{
    // 跨过 tCloseMs 后,slot 走完整个生命周期,m_pending 中对应 trackId 被回收。
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;

    pushSlot(bc, /*trackId*/ 7, /*boardId*/ 1, /*mask*/ 0x0001,
             /*tOpen*/ 100, /*tClose*/ 200,
             /*sentOpen*/ true,  /*sentClose*/ false);

    QVERIFY(bc.m_pending.contains(7));
    const auto actions = bc.computeTickActions(/*now=*/ 250);

    // close 这一帧应出现在位图里
    QVERIFY(!actions.closeBitmap11.isEmpty());
    QCOMPARE(static_cast<quint8>(actions.closeBitmap11.at(0)), quint8(0x01));
    QVERIFY(actions.openBitmap11.isEmpty());
    // 该 track 所有 slot 已全程结束 → 回收
    QVERIFY(!bc.m_pending.contains(7));
}

void BoardControlTest::computeTickActions_reportsCompletedTrackIds()
{
    // B3 修复:computeTickActions 应把"本拍因所有 slot 都 sentClose 而从
    // m_pending 移除的 trackId"装进 actions.completedTrackIds,让 onValveTick
    // emit pulsesCompleted() 通知 Dispatcher 同步释放 SortTask。
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;

    // trackId 7:已开,这一拍 close → 走完
    pushSlot(bc, /*trackId*/ 7, /*boardId*/ 1, /*mask*/ 0x0001,
             /*tOpen*/ 100, /*tClose*/ 200,
             /*sentOpen*/ true,  /*sentClose*/ false);
    // trackId 8:已开未关,这一拍还没到 tClose → 不会走完
    pushSlot(bc, /*trackId*/ 8, /*boardId*/ 2, /*mask*/ 0x0002,
             /*tOpen*/ 100, /*tClose*/ 400,
             /*sentOpen*/ true,  /*sentClose*/ false);
    // trackId 9:本拍才到 tOpen,且 tClose 也已过 → open + close 同拍,走完
    pushSlot(bc, /*trackId*/ 9, /*boardId*/ 3, /*mask*/ 0x0004,
             /*tOpen*/ 200, /*tClose*/ 230,
             /*sentOpen*/ false, /*sentClose*/ false);

    const auto actions = bc.computeTickActions(/*now=*/ 250);

    // 跑完的两个 trackId 都应进 completedTrackIds(顺序与 QMap 迭代一致)
    QCOMPARE(actions.completedTrackIds.size(), 2);
    QVERIFY(actions.completedTrackIds.contains(7));
    QVERIFY(actions.completedTrackIds.contains(9));
    QVERIFY(!actions.completedTrackIds.contains(8));   // 还没走完

    // m_pending 同步只留 8
    QVERIFY(!bc.m_pending.contains(7));
    QVERIFY( bc.m_pending.contains(8));
    QVERIFY(!bc.m_pending.contains(9));
}

void BoardControlTest::onSessionStop_forceClosesOpenSlotsViaSingleFrame()
{
    // stop 时若仍有"已开未关"slot,必须强制关阀,而且要走 0x04 单帧合并;
    // m_fd<0 让 writeFrame 直接 return false,但状态机必须把 sentClose 置 1、
    // m_pending 清空。
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;
    pushSlot(bc, /*trackId*/ 1, /*boardId*/ 1, /*mask*/ 0x0001,
             /*tOpen*/ 100, /*tClose*/ 200, /*sentOpen*/ true);
    pushSlot(bc, /*trackId*/ 2, /*boardId*/ 3, /*mask*/ 0x0004,
             /*tOpen*/ 150, /*tClose*/ 250, /*sentOpen*/ true);

    bc.onSessionStop();

    QCOMPARE(bc.m_sessionActive, false);
    QVERIFY(bc.m_pending.isEmpty());
}

// =============================================================================
// 协议 §5: 相邻帧间隔 ≥10 ms — 纯函数测试,不实际 sleep,确定性快。
// writeFrameLocked 内部直接拿这个等待时长去 QThread::msleep,因此
// 测纯函数等价于测帧间隔策略本身。
// =============================================================================

void BoardControlTest::computeFrameGapWaitMs_firstFrameNoWait()
{
    // lastTxMs=0(初始状态,从未发送过) → 不等
    QCOMPARE(boardControl::computeFrameGapWaitMs(0,    100, 10), qint64(0));
    QCOMPARE(boardControl::computeFrameGapWaitMs(-1,   100, 10), qint64(0));
}

void BoardControlTest::computeFrameGapWaitMs_withinGapReturnsRemaining()
{
    // 100ms 写过、当前 105ms、间隔阈值 10ms → 还需等 5ms
    QCOMPARE(boardControl::computeFrameGapWaitMs(100, 105, 10), qint64(5));
    // 上一帧 100ms 写过、当前还在同一 ms → 等满 10ms
    QCOMPARE(boardControl::computeFrameGapWaitMs(100, 100, 10), qint64(10));
}

void BoardControlTest::computeFrameGapWaitMs_beyondGapReturnsZero()
{
    // 间隔已经过去 → 不再等
    QCOMPARE(boardControl::computeFrameGapWaitMs(100, 200, 10), qint64(0));
    QCOMPARE(boardControl::computeFrameGapWaitMs(100, 110, 10), qint64(0));
    QCOMPARE(boardControl::computeFrameGapWaitMs(100, 111, 10), qint64(0));
}

// =============================================================================
// 编码器让位窗口
// =============================================================================

void BoardControlTest::valveImminent_returnsTrueWhenOpenWithinWindow()
{
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;
    // pulse 50ms 后才开,落在默认 100ms 让位窗口里 → 应让位
    pushSlot(bc, 1, 1, 0x0001,
             /*tOpen*/ 1050, /*tClose*/ 1150,
             /*sentOpen*/ false, /*sentClose*/ false);
    QVERIFY(bc.valveImminent(/*now=*/ 1000, /*win=*/ 100));
}

void BoardControlTest::valveImminent_returnsTrueWhenCloseWithinWindow()
{
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;
    // 已经开了未关,close 还有 30ms → 让位
    pushSlot(bc, 1, 1, 0x0001,
             /*tOpen*/ 900, /*tClose*/ 1030,
             /*sentOpen*/ true, /*sentClose*/ false);
    QVERIFY(bc.valveImminent(/*now=*/ 1000, /*win=*/ 100));
}

void BoardControlTest::valveImminent_returnsFalseOutsideWindow()
{
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;
    // pulse 500ms 后才开,远超 100ms 让位窗口 → 不让位、本轮可以查编码器
    pushSlot(bc, 1, 1, 0x0001,
             /*tOpen*/ 1500, /*tClose*/ 1550,
             /*sentOpen*/ false, /*sentClose*/ false);
    QCOMPARE(bc.valveImminent(/*now=*/ 1000, /*win=*/ 100), false);
}

void BoardControlTest::valveImminent_returnsFalseForFullyClosedSlots()
{
    boardControl bc;
    bc.m_sessionActive    = true;
    bc.m_channelsPerBoard = 9;
    // 已全程完结 slot 不应该再让位(其实通常会被 computeTickActions 回收)
    pushSlot(bc, 1, 1, 0x0001, 900, 950,
             /*sentOpen*/ true, /*sentClose*/ true);
    QCOMPARE(bc.valveImminent(/*now=*/ 1000, /*win=*/ 100), false);
}

QObject* makeBoardControlTest() { return new BoardControlTest; }

#include "test_boardcontrol.moc"
