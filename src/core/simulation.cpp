/*
 *  Copyright (c) 2026, The OTNS Authors.
 *  All rights reserved.
 *
 *  Redistribution and use in source and binary forms, with or without
 *  modification, are permitted provided that the following conditions are met:
 *  1. Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *  2. Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer in the
 *     documentation and/or other materials provided with the distribution.
 *  3. Neither the name of the copyright holder nor the
 *     names of its contributors may be used to endorse or promote products
 *     derived from this software without specific prior written permission.
 *
 *  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 *  AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 *  IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 *  ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 *  LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 *  CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 *  SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 *  INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 *  CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 *  ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 *  POSSIBILITY OF SUCH DAMAGE.
 */

#include "core/simulation.hpp"

#include <openthread/cli.h>
#include <openthread/dataset.h>
#include <openthread/error.h>
#include <openthread/ip6.h>
#include <openthread/link.h>
#include <openthread/thread.h>
#include <openthread/thread_ftd.h>
#include <openthread/trel.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <set>
#include <thread>
#include <unordered_map>

#include "nexus_core.hpp"
#include "nexus_node.hpp"
#include "nexus_observer.hpp"
#include "nexus_prng.hpp"
#include "nexus_radio_model.hpp"
#include "core/path_security.hpp"
#include "core/wpan_dissector.hpp"

namespace otns {

namespace {

ot::Nexus::RadioModel::Preset ToNexusPreset(Rf::RadioModelPreset aPreset)
{
    switch (aPreset)
    {
    case Rf::RadioModelPreset::kIdeal:
        return ot::Nexus::RadioModel::kIdeal;
    case Rf::RadioModelPreset::kIdealRssi:
        return ot::Nexus::RadioModel::kIdealRssi;
    case Rf::RadioModelPreset::kMutualInterference:
        return ot::Nexus::RadioModel::kMutualInterference;
    case Rf::RadioModelPreset::kMidisc:
        return ot::Nexus::RadioModel::kMidisc;
    case Rf::RadioModelPreset::kOutdoor:
        return ot::Nexus::RadioModel::kOutdoor;
    }

    return ot::Nexus::RadioModel::kMutualInterference;
}

Rf::RadioModelParams FromNexusParams(const ot::Nexus::RadioModel::Params &aParams)
{
    Rf::RadioModelParams out;

    out.mMeterPerUnit         = aParams.mMeterPerUnit;
    out.mIsDiscLimit          = aParams.mIsDiscLimit;
    out.mUse3gppPathloss      = aParams.mUse3gppPathloss;
    out.mEnableInterference   = aParams.mEnableInterference;
    out.mRssiMinDbm           = aParams.mRssiMinDbm;
    out.mRssiMaxDbm           = aParams.mRssiMaxDbm;
    out.mExponentDb           = aParams.mExponentDb;
    out.mFixedLossDb          = aParams.mFixedLossDb;
    out.mNlosExponentDb       = aParams.mNlosExponentDb;
    out.mNlosFixedLossDb      = aParams.mNlosFixedLossDb;
    out.mNoiseFloorDbm        = aParams.mNoiseFloorDbm;
    out.mSnrMinThresholdDb    = aParams.mSnrMinThresholdDb;
    out.mShadowFadingSigmaDb  = aParams.mShadowFadingSigmaDb;
    out.mTimeFadingSigmaMaxDb = aParams.mTimeFadingSigmaMaxDb;
    out.mMeanTimeFadingChange = aParams.mMeanTimeFadingChange;

    return out;
}

ot::Nexus::RadioModel::Params ToNexusParams(const Rf::RadioModelParams &aParams, Rf::RadioModelPreset aPreset)
{
    ot::Nexus::RadioModel::Params out = ot::Nexus::RadioModel::Params::FromPreset(ToNexusPreset(aPreset));

    out.mMeterPerUnit         = aParams.mMeterPerUnit;
    out.mIsDiscLimit          = aParams.mIsDiscLimit;
    out.mUse3gppPathloss      = aParams.mUse3gppPathloss;
    out.mEnableInterference   = aParams.mEnableInterference;
    out.mRssiMinDbm           = aParams.mRssiMinDbm;
    out.mRssiMaxDbm           = aParams.mRssiMaxDbm;
    out.mExponentDb           = aParams.mExponentDb;
    out.mFixedLossDb          = aParams.mFixedLossDb;
    out.mNlosExponentDb       = aParams.mNlosExponentDb;
    out.mNlosFixedLossDb      = aParams.mNlosFixedLossDb;
    out.mNoiseFloorDbm        = aParams.mNoiseFloorDbm;
    out.mSnrMinThresholdDb    = aParams.mSnrMinThresholdDb;
    out.mShadowFadingSigmaDb  = aParams.mShadowFadingSigmaDb;
    out.mTimeFadingSigmaMaxDb = aParams.mTimeFadingSigmaMaxDb;
    out.mMeanTimeFadingChange = aParams.mMeanTimeFadingChange;

    return out;
}

} // namespace

namespace Rf {

RadioModelParams RadioModelParams::FromPreset(RadioModelPreset aPreset)
{
    return FromNexusParams(ot::Nexus::RadioModel::Params::FromPreset(ToNexusPreset(aPreset)));
}

} // namespace Rf

namespace Core {

namespace {

static constexpr uint64_t kPacedSliceUs       = 10000; // 10 ms virtual slice for real-time pacing
static constexpr uint64_t kExternalPrngSalt   = 0xA5A55A5AF0F00F0FULL;
static constexpr size_t   kMaxStoredNodeLogs  = 256;
static constexpr uint32_t kNexusBroadcastDest = 0xFFFFu;

int8_t ClampToInt8(double aValue)
{
    if (!std::isfinite(aValue))
    {
        return Rf::kRssiInvalidInt8;
    }

    double rounded = std::round(aValue);

    if (rounded < -128.0)
    {
        return -128;
    }
    if (rounded > 127.0)
    {
        return 127;
    }

    return static_cast<int8_t>(rounded);
}

DeviceRole ToDeviceRole(otDeviceRole aRole)
{
    switch (aRole)
    {
    case OT_DEVICE_ROLE_DISABLED:
        return DeviceRole::kDisabled;
    case OT_DEVICE_ROLE_DETACHED:
        return DeviceRole::kDetached;
    case OT_DEVICE_ROLE_CHILD:
        return DeviceRole::kChild;
    case OT_DEVICE_ROLE_ROUTER:
        return DeviceRole::kRouter;
    case OT_DEVICE_ROLE_LEADER:
        return DeviceRole::kLeader;
    default:
        return DeviceRole::kDisabled;
    }
}

otDeviceRole ToOtDeviceRole(DeviceRole aRole)
{
    switch (aRole)
    {
    case DeviceRole::kDisabled:
        return OT_DEVICE_ROLE_DISABLED;
    case DeviceRole::kDetached:
        return OT_DEVICE_ROLE_DETACHED;
    case DeviceRole::kChild:
        return OT_DEVICE_ROLE_CHILD;
    case DeviceRole::kRouter:
        return OT_DEVICE_ROLE_ROUTER;
    case DeviceRole::kLeader:
        return OT_DEVICE_ROLE_LEADER;
    }

    return OT_DEVICE_ROLE_DISABLED;
}

bool ParseHexBytes(const std::string &aHex, uint8_t *aOut, size_t aExpectedBytes)
{
    if (aHex.size() != aExpectedBytes * 2)
    {
        return false;
    }

    auto parseNibble = [](char aCh) -> int {
        if (aCh >= '0' && aCh <= '9')
        {
            return aCh - '0';
        }
        if (aCh >= 'a' && aCh <= 'f')
        {
            return 10 + (aCh - 'a');
        }
        if (aCh >= 'A' && aCh <= 'F')
        {
            return 10 + (aCh - 'A');
        }
        return -1;
    };

    for (size_t i = 0; i < aExpectedBytes; ++i)
    {
        int hi = parseNibble(aHex[i * 2]);
        int lo = parseNibble(aHex[i * 2 + 1]);

        if (hi < 0 || lo < 0)
        {
            return false;
        }
        aOut[i] = static_cast<uint8_t>((hi << 4) | lo);
    }

    return true;
}

NodeKpi FromNexusNodeKpi(const ot::Nexus::NodeKpi &aSrc)
{
    NodeKpi dst;

    dst.mTxFrames        = aSrc.mTxFrames;
    dst.mTxBytes         = aSrc.mTxBytes;
    dst.mTxAirtimeUs     = aSrc.mTxAirtimeUs;
    dst.mTxAcked         = aSrc.mTxAcked;
    dst.mTxNoAck         = aSrc.mTxNoAck;
    dst.mTxCcaFail       = aSrc.mTxCcaFail;
    dst.mRxOk            = aSrc.mRxOk;
    dst.mRxFcsErr        = aSrc.mRxFcsErr;
    dst.mRxBytes         = aSrc.mRxBytes;
    dst.mMacDataFrames   = aSrc.mMacDataFrames;
    dst.mMacAckFrames    = aSrc.mMacAckFrames;
    dst.mMacCmdFrames    = aSrc.mMacCmdFrames;
    dst.mMacBeaconFrames = aSrc.mMacBeaconFrames;
    dst.mRoleChanges     = aSrc.mRoleChanges;

    return dst;
}

/**
 * Thin SimNode adapter wrapping an in-process `ot::Nexus::Node` managed by `ot::Nexus::Core`.
 */
class NexusSimNode final : public SimNode
{
public:
    NexusSimNode(ot::Nexus::Node &aNode, const NodeConfig &aConfig, const SimulationConfig &aSimConfig)
        : mNode(&aNode)
        , mId(aNode.GetId())
        , mPos(aConfig.mPos)
        , mRadioRange(aConfig.mRadioRange)
        , mLabel(aConfig.mLabel)
    {
        mNode->SetPosition(static_cast<float>(aConfig.mPos.mX), static_cast<float>(aConfig.mPos.mY),
                           static_cast<float>(aConfig.mPos.mZ));
        mNode->SetRadioRange(static_cast<float>(aConfig.mRadioRange));
        mNode->SetCliOutputCallback(&NexusSimNode::HandleCliOutput, this);

        otInstance *otInst = &mNode->GetInstance();

#if OPENTHREAD_CONFIG_RADIO_LINK_TREL_ENABLE
        otTrelSetEnabled(otInst, false);
#endif

        if (aConfig.mAutoStart)
        {
            ConfigureInitialDataset(otInst, aConfig, aSimConfig);
        }
    }

    ~NexusSimNode(void) override
    {
        if (mNode != nullptr)
        {
            mNode->SetCliOutputCallback(nullptr, nullptr);
            mNode = nullptr;
        }
    }

    void DetachNexusNode(void)
    {
        if (mNode != nullptr)
        {
            mNode->SetCliOutputCallback(nullptr, nullptr);
            mNode = nullptr;
        }
    }

    void AppendLog(const char *aLine)
    {
        if (aLine == nullptr)
        {
            return;
        }
        if (mLogs.size() >= kMaxStoredNodeLogs)
        {
            mLogs.erase(mLogs.begin());
        }
        mLogs.emplace_back(aLine);
    }

    Rf::NodeId     GetId(void) const override { return mId; }
    NodeKind       GetKind(void) const override { return NodeKind::kInProc; }
    Rf::Position3D GetPosition(void) const override { return mPos; }

    void SetPosition(Rf::Position3D aPos) override
    {
        mPos = aPos;
        if (mNode != nullptr)
        {
            mNode->SetPosition(static_cast<float>(aPos.mX), static_cast<float>(aPos.mY), static_cast<float>(aPos.mZ));
        }
    }

    bool IsEnabled(void) const override { return (mNode != nullptr) && mNode->IsPowered(); }

    void SetEnabled(bool aEnabled) override
    {
        if (mNode != nullptr)
        {
            mNode->SetPowered(aEnabled);
        }
    }

    bool HasPendingTasklets(void) const override { return false; }
    void ProcessTasklets(void) override {}

    std::string ExecuteCli(const std::string &aCommand) override
    {
        mCliOutput.clear();
        if (mNode == nullptr || !mNode->IsPowered())
        {
            return "Error: CLI unavailable\n";
        }

        ot::Error err = mNode->InputCliLine(aCommand.c_str());

        if (err != ot::kErrorNone && mCliOutput.empty())
        {
            return "Error: CLI command failed\n";
        }

        return TakeCliOutput();
    }

    std::string TakeCliOutput(void) override
    {
        std::string out;

        out.swap(mCliOutput);

        return out;
    }

    NodeSnapshot GetSnapshot(void) const override
    {
        NodeSnapshot snap;

        snap.mId         = mId;
        snap.mKind       = NodeKind::kInProc;
        snap.mPos        = mPos;
        snap.mRadioRange = mRadioRange;
        snap.mLabel      = mLabel;
        snap.mEnabled    = (mNode != nullptr) && mNode->IsPowered();

        if (mNode != nullptr)
        {
            otInstance         *otInst = &mNode->GetInstance();
            const otExtAddress *ext    = otLinkGetExtendedAddress(otInst);

            snap.mRole        = ToDeviceRole(otThreadGetDeviceRole(otInst));
            snap.mRloc16      = otThreadGetRloc16(otInst);
            snap.mPartitionId = otThreadGetPartitionId(otInst);

            if (ext != nullptr)
            {
                char hex[17];

                std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x%02x%02x", ext->m8[0], ext->m8[1], ext->m8[2],
                              ext->m8[3], ext->m8[4], ext->m8[5], ext->m8[6], ext->m8[7]);
                snap.mExtAddr = hex;
            }

            if (snap.mRole == DeviceRole::kChild)
            {
                otRouterInfo parentInfo;

                std::memset(&parentInfo, 0, sizeof(parentInfo));
                if (otThreadGetParentInfo(otInst, &parentInfo) == OT_ERROR_NONE)
                {
                    snap.mParentRloc16 = parentInfo.mRloc16;
                }
            }

            otNeighborInfoIterator iter = OT_NEIGHBOR_INFO_ITERATOR_INIT;
            otNeighborInfo         ninfo;

            while (otThreadGetNextNeighborInfo(otInst, &iter, &ninfo) == OT_ERROR_NONE)
            {
                NeighborLinkSnapshot link;

                link.mRloc16  = ninfo.mRloc16;
                link.mRssiDbm = ninfo.mAverageRssi;
                link.mLqi     = ninfo.mLinkQualityIn;
                link.mIsChild = ninfo.mIsChild;
                snap.mNeighbors.push_back(link);
            }
        }

        return snap;
    }

    bool OnRadioRxDone(const RawFrame &aRxFrame, RawFrame &aAckOut) override
    {
        (void)aRxFrame;
        (void)aAckOut;
        return false;
    }

private:
    static int HandleCliOutput(void *aContext, const char *aFormat, va_list aArgs)
    {
        auto *self = static_cast<NexusSimNode *>(aContext);
        char  buf[1024];
        int   n = std::vsnprintf(buf, sizeof(buf), aFormat, aArgs);

        if (n > 0)
        {
            size_t toAppend = std::min(static_cast<size_t>(n), sizeof(buf) - 1);

            self->mCliOutput.append(buf, toAppend);
        }

        return n;
    }

    static void ConfigureInitialDataset(otInstance             *aInstance,
                                        const NodeConfig       &aConfig,
                                        const SimulationConfig &aSimConfig)
    {
        static constexpr uint8_t kExtPanId[8] = {0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x22, 0x22};
        static constexpr char    kNetName[]   = "OTNSv3";

        otOperationalDataset dataset;
        otLinkModeConfig     mode;

        std::memset(&dataset, 0, sizeof(dataset));

        dataset.mActiveTimestamp.mSeconds             = 1;
        dataset.mComponents.mIsActiveTimestampPresent = true;

        dataset.mChannel                      = aSimConfig.mChannel;
        dataset.mComponents.mIsChannelPresent = true;

        dataset.mPanId                      = aSimConfig.mPanId;
        dataset.mComponents.mIsPanIdPresent = true;

        std::memcpy(dataset.mNetworkName.m8, kNetName, sizeof(kNetName) - 1);
        dataset.mComponents.mIsNetworkNamePresent = true;

        std::memcpy(dataset.mExtendedPanId.m8, kExtPanId, sizeof(kExtPanId));
        dataset.mComponents.mIsExtendedPanIdPresent = true;

        if (ParseHexBytes(aSimConfig.mNetworkKey, dataset.mNetworkKey.m8, OT_NETWORK_KEY_SIZE))
        {
            dataset.mComponents.mIsNetworkKeyPresent = true;
        }

        (void)otDatasetSetActive(aInstance, &dataset);

        std::memset(&mode, 0, sizeof(mode));
        switch (aConfig.mType)
        {
        case NodeType::kRouter:
            mode.mRxOnWhenIdle = true;
            mode.mDeviceType   = true;
            mode.mNetworkData  = true;
            break;
        case NodeType::kFed:
            mode.mRxOnWhenIdle = true;
            mode.mDeviceType   = true;
            mode.mNetworkData  = true;
            (void)otThreadSetRouterEligible(aInstance, false);
            break;
        case NodeType::kMed:
            mode.mRxOnWhenIdle = true;
            mode.mDeviceType   = false;
            mode.mNetworkData  = true;
            break;
        case NodeType::kSed:
            mode.mRxOnWhenIdle = false;
            mode.mDeviceType   = false;
            mode.mNetworkData  = false;
            break;
        }

        (void)otThreadSetLinkMode(aInstance, mode);
        (void)otIp6SetEnabled(aInstance, true);
        (void)otThreadSetEnabled(aInstance, true);
    }

    ot::Nexus::Node         *mNode = nullptr;
    Rf::NodeId               mId   = Rf::kInvalidNodeId;
    Rf::Position3D           mPos;
    double                   mRadioRange = Rf::kDefaultRadioRange;
    std::string              mLabel;
    std::string              mCliOutput;
    std::vector<std::string> mLogs;
};

} // namespace

struct Simulation::Impl final : public ot::Nexus::Observer
{
    struct ScheduledClosure
    {
        Impl                         *mImpl    = nullptr;
        EventId                       mId      = kInvalidEventId;
        ot::Nexus::Scheduler::EventId mNexusId = ot::Nexus::Scheduler::kInvalidEventId;
        std::function<void(void)>     mFn;
    };

    explicit Impl(Simulation &aSim)
        : mSim(aSim)
    {
        mCore.SetLogToStdout(false);
        mCore.SetRandomSeed(mSim.mConfig.mSeed);
        mCore.GetRadioModel().SetPreset(ToNexusPreset(mSim.mConfig.mRfPreset));
        mExternalPrng.Seed(mSim.mConfig.mSeed ^ kExternalPrngSalt);
        mCore.AddObserver(*this);
    }

    ~Impl(void) override
    {
        CancelAllClosures();
        mCore.RemoveObserver(*this);
    }

    void CancelAllClosures(void)
    {
        for (auto &pair : mClosures)
        {
            if (pair.second->mNexusId != ot::Nexus::Scheduler::kInvalidEventId)
            {
                mCore.GetScheduler().Cancel(pair.second->mNexusId);
            }
        }
        mClosures.clear();
        mNextClosureId = 1;
    }

    EventId ScheduleAt(uint64_t aTargetUs, std::function<void(void)> aCallback)
    {
        if (!aCallback)
        {
            return kInvalidEventId;
        }

        auto    closure = std::make_unique<ScheduledClosure>();
        EventId id      = mNextClosureId++;
        closure->mImpl  = this;
        closure->mId    = id;
        closure->mFn    = std::move(aCallback);

        ScheduledClosure *raw = closure.get();

        closure->mNexusId = mCore.GetScheduler().ScheduleAt(aTargetUs, &Impl::HandleScheduledClosure, raw);
        if (closure->mNexusId == ot::Nexus::Scheduler::kInvalidEventId)
        {
            return kInvalidEventId;
        }

        mClosures.emplace(id, std::move(closure));

        return id;
    }

    void CancelEvent(EventId aId)
    {
        auto it = mClosures.find(aId);

        if (it == mClosures.end())
        {
            return;
        }

        if (it->second->mNexusId != ot::Nexus::Scheduler::kInvalidEventId)
        {
            mCore.GetScheduler().Cancel(it->second->mNexusId);
        }
        mClosures.erase(it);
    }

    static void HandleScheduledClosure(void *aContext)
    {
        auto   *raw  = static_cast<ScheduledClosure *>(aContext);
        Impl   *self = raw->mImpl;
        EventId id   = raw->mId;
        auto    it   = self->mClosures.find(id);

        if (it == self->mClosures.end())
        {
            return;
        }

        std::unique_ptr<ScheduledClosure> owned = std::move(it->second);

        self->mClosures.erase(it);
        if (owned->mFn)
        {
            owned->mFn();
        }
    }

    // External node callbacks bridged from ot::Nexus::Core
    static void HandleExternalRadioRx(uint32_t                               aNodeId,
                                      const ot::Nexus::ExternalRadioRxFrame &aRxFrame,
                                      ot::Nexus::ExternalRadioAck           &aOutAck,
                                      void                                  *aContext)
    {
        auto *self = static_cast<Impl *>(aContext);
        auto  it   = self->mSim.mNodes.find(aNodeId);

        if (it == self->mSim.mNodes.end() || !it->second->IsEnabled() || aRxFrame.mPsdu == nullptr ||
            aRxFrame.mLength == 0)
        {
            return;
        }

        RawFrame rx;
        RawFrame ackOut;

        rx.mChannel     = aRxFrame.mChannel;
        rx.mRssiDbm     = aRxFrame.mRssi;
        rx.mLqi         = aRxFrame.mLqi;
        rx.mTimestampUs = aRxFrame.mTimestampUs;
        rx.mPsdu.assign(aRxFrame.mPsdu, aRxFrame.mPsdu + aRxFrame.mLength);

        if (it->second->OnRadioRxDone(rx, ackOut) && !ackOut.mPsdu.empty() &&
            ackOut.mPsdu.size() <= sizeof(aOutAck.mPsdu))
        {
            std::memcpy(aOutAck.mPsdu, ackOut.mPsdu.data(), ackOut.mPsdu.size());
            aOutAck.mLength = static_cast<uint16_t>(ackOut.mPsdu.size());
        }
    }

    static void HandleExternalRadioTxDone(uint32_t                           aNodeId,
                                          const ot::Nexus::ExternalRadioAck *aAck,
                                          ot::Error                          aError,
                                          void                              *aContext)
    {
        auto *self = static_cast<Impl *>(aContext);
        auto  it   = self->mPendingExtTxDone.find(aNodeId);

        if (it == self->mPendingExtTxDone.end())
        {
            return;
        }

        TxDoneCallback cb = std::move(it->second);

        self->mPendingExtTxDone.erase(it);

        std::optional<RawFrame> ackOpt;

        if (aAck != nullptr && aAck->mLength > 0 && aAck->mLength <= sizeof(aAck->mPsdu))
        {
            RawFrame ack;

            ack.mRssiDbm     = aAck->mRssi;
            ack.mLqi         = aAck->mLqi;
            ack.mTimestampUs = self->mCore.GetNowMicro64();
            ack.mPsdu.assign(aAck->mPsdu, aAck->mPsdu + aAck->mLength);
            ackOpt = std::move(ack);
        }

        if (cb)
        {
            cb(ackOpt, static_cast<uint8_t>(aError));
        }
    }

    static void HandleExternalEnergyScanDone(uint32_t aNodeId, int8_t aMaxRssi, void *aContext)
    {
        auto *self = static_cast<Impl *>(aContext);
        auto  it   = self->mPendingExtScanDone.find(aNodeId);

        if (it == self->mPendingExtScanDone.end())
        {
            return;
        }

        EnergyScanDoneCallback cb = std::move(it->second);

        self->mPendingExtScanDone.erase(it);

        if (cb)
        {
            cb(aMaxRssi);
        }
    }

    static constexpr uint8_t kIpProtoUdp   = 17;
    static constexpr uint8_t kIpProtoIcmp6 = 58;
    static constexpr size_t  kIp6HdrSize   = 40;
    static constexpr size_t  kUdpHdrSize   = 8;

    static void PutU16Be(uint8_t *aBuf, uint16_t aVal)
    {
        aBuf[0] = static_cast<uint8_t>((aVal >> 8u) & 0xFFu);
        aBuf[1] = static_cast<uint8_t>(aVal & 0xFFu);
    }

    static uint16_t ReadU16Be(const uint8_t *aBuf)
    {
        return static_cast<uint16_t>((static_cast<uint16_t>(aBuf[0]) << 8u) | aBuf[1]);
    }

    static bool EncodeInfraIfIp6Packet(const NetPacket &aPacket, std::vector<uint8_t> &aOut)
    {
        aOut.clear();

        // Pass through packets that already carry a valid IPv6 header with matching payload length.
        if (aPacket.mDstPort == 0 && aPacket.mPayload.size() >= kIp6HdrSize && ((aPacket.mPayload[0] >> 4u) == 6u))
        {
            uint16_t payloadLen = ReadU16Be(aPacket.mPayload.data() + 4);

            if (aPacket.mPayload.size() == (kIp6HdrSize + static_cast<size_t>(payloadLen)) &&
                aPacket.mPayload.size() <= std::numeric_limits<uint16_t>::max())
            {
                aOut = aPacket.mPayload;
                return true;
            }
        }

        Ip6Addr srcIp6 =
            (aPacket.mSrcIp6 == Ip6Addr{}) ? NetFabric::MakeNodeLinkLocalIp6(aPacket.mSrcNodeId) : aPacket.mSrcIp6;

        if (aPacket.mDstPort != 0)
        {
            size_t udpLen = kUdpHdrSize + aPacket.mPayload.size();

            if (udpLen > std::numeric_limits<uint16_t>::max() ||
                (kIp6HdrSize + udpLen) > std::numeric_limits<uint16_t>::max())
            {
                return false;
            }

            aOut.resize(kIp6HdrSize + udpLen, 0);
            aOut[0] = 0x60u;
            PutU16Be(aOut.data() + 4, static_cast<uint16_t>(udpLen));
            aOut[6] = kIpProtoUdp;
            aOut[7] = 64u;
            std::memcpy(aOut.data() + 8, srcIp6.data(), srcIp6.size());
            std::memcpy(aOut.data() + 24, aPacket.mDstIp6.data(), aPacket.mDstIp6.size());

            PutU16Be(aOut.data() + kIp6HdrSize + 0, aPacket.mSrcPort);
            PutU16Be(aOut.data() + kIp6HdrSize + 2, aPacket.mDstPort);
            PutU16Be(aOut.data() + kIp6HdrSize + 4, static_cast<uint16_t>(udpLen));
            if (!aPacket.mPayload.empty())
            {
                std::memcpy(aOut.data() + kIp6HdrSize + kUdpHdrSize, aPacket.mPayload.data(), aPacket.mPayload.size());
            }
            return true;
        }

        if (aPacket.mPayload.size() > (std::numeric_limits<uint16_t>::max() - kIp6HdrSize))
        {
            return false;
        }

        aOut.resize(kIp6HdrSize + aPacket.mPayload.size(), 0);
        aOut[0] = 0x60u;
        PutU16Be(aOut.data() + 4, static_cast<uint16_t>(aPacket.mPayload.size()));
        aOut[6] = kIpProtoIcmp6;
        aOut[7] = 255u;
        std::memcpy(aOut.data() + 8, srcIp6.data(), srcIp6.size());
        std::memcpy(aOut.data() + 24, aPacket.mDstIp6.data(), aPacket.mDstIp6.size());
        if (!aPacket.mPayload.empty())
        {
            std::memcpy(aOut.data() + kIp6HdrSize, aPacket.mPayload.data(), aPacket.mPayload.size());
        }

        return true;
    }

    static void HandleExternalInfraIfRx(uint32_t aNodeId, const uint8_t *aBytes, uint16_t aLength, void *aContext)
    {
        auto *self = static_cast<Impl *>(aContext);
        auto  it   = self->mSim.mNodes.find(aNodeId);

        if (it == self->mSim.mNodes.end() || !it->second->IsEnabled() || aBytes == nullptr || aLength < kIp6HdrSize ||
            ((aBytes[0] >> 4u) != 6u))
        {
            return;
        }

        NetPacket pkt;
        uint16_t  ipPayloadLen = ReadU16Be(aBytes + 4);
        size_t    packetEnd    = std::min<size_t>(aLength, kIp6HdrSize + static_cast<size_t>(ipPayloadLen));
        uint8_t   nextHeader   = aBytes[6];

        std::memcpy(pkt.mSrcIp6.data(), aBytes + 8, pkt.mSrcIp6.size());
        std::memcpy(pkt.mDstIp6.data(), aBytes + 24, pkt.mDstIp6.size());

        if (!NetFabric::IsMulticastIp6(pkt.mDstIp6) && pkt.mDstIp6 != NetFabric::MakeNodeLinkLocalIp6(aNodeId) &&
            pkt.mDstIp6 != NetFabric::MakeNodeBackboneIp6(aNodeId))
        {
            return;
        }

        if (nextHeader == kIpProtoIcmp6)
        {
            pkt.mSrcPort = 0;
            pkt.mDstPort = 0;
            pkt.mPayload.assign(aBytes + kIp6HdrSize, aBytes + packetEnd);
        }
        else if (nextHeader == kIpProtoUdp && packetEnd >= (kIp6HdrSize + kUdpHdrSize))
        {
            pkt.mSrcPort = ReadU16Be(aBytes + kIp6HdrSize + 0);
            pkt.mDstPort = ReadU16Be(aBytes + kIp6HdrSize + 2);
            pkt.mPayload.assign(aBytes + kIp6HdrSize + kUdpHdrSize, aBytes + packetEnd);
        }
        else
        {
            pkt.mPayload.assign(aBytes, aBytes + packetEnd);
        }

        it->second->OnInfraIfPacket(pkt);
    }

    // ot::Nexus::Observer overrides
    void OnNodeStateChanged(ot::Nexus::Node *aNode) override { (void)aNode; }

    void OnLinkUpdate(uint32_t aSrcId, uint32_t aDstId, bool aIsActive) override
    {
        (void)aSrcId;
        (void)aDstId;
        (void)aIsActive;
    }

    void OnPacketEvent(const PacketEvent &aEvent) override
    {
        if (aEvent.mData == nullptr || aEvent.mLength == 0 || !mSim.mPacketObserver)
        {
            return;
        }

        MacFrameInfo      macInfo = DissectWpanFrame(aEvent.mData, aEvent.mLength, aEvent.mChannel);
        PacketObservation obs;

        obs.mTimestampUs = aEvent.mTimestampUs;
        obs.mSrcId       = aEvent.mSenderId;
        obs.mDstId       = Rf::kInvalidNodeId;
        obs.mChannel     = aEvent.mChannel;
        obs.mDurationUs  = aEvent.mDurationUs;
        obs.mRssiDbm     = aEvent.mTxPowerDbm;
        obs.mFrameLen    = aEvent.mLength;
        obs.mProtocol    = (aEvent.mIsAck || macInfo.mFrameType == MacFrameType::kAck) ? "802.15.4-ACK" : "802.15.4";
        obs.mSummary     = macInfo.ToSummaryString();

        if (aEvent.mDestinationId != kNexusBroadcastDest && aEvent.mDestinationId != ot::Nexus::kInvalidNodeId)
        {
            obs.mDstId = aEvent.mDestinationId;
        }
        else if (macInfo.mValid && !macInfo.IsBroadcast() && macInfo.mDstAddrMode == MacAddrMode::kShort)
        {
            for (const auto &pair : mSim.mNodes)
            {
                if (pair.first != aEvent.mSenderId && pair.second->GetSnapshot().mRloc16 == macInfo.mDstAddrShort)
                {
                    obs.mDstId = pair.first;
                    break;
                }
            }
        }

        mSim.mPacketObserver(obs);
    }

    void OnClearEvents(void) override {}
    void OnHeartbeat(uint64_t aTimestampUs) override { (void)aTimestampUs; }

    void OnLogOutput(uint32_t aNodeId, otLogLevel aLogLevel, const char *aLogLine) override
    {
        (void)aLogLevel;

        auto it = mInProcNodes.find(aNodeId);

        if (it != mInProcNodes.end())
        {
            it->second->AppendLog(aLogLine);
        }
    }

    void DumpState(void) override {}
    bool IsConnected(void) const override { return true; }

    Simulation                                                    &mSim;
    ot::Nexus::Core                                                mCore;
    ot::Nexus::Prng                                                mExternalPrng;
    EventId                                                        mNextClosureId = 1;
    std::unordered_map<EventId, std::unique_ptr<ScheduledClosure>> mClosures;
    std::unordered_map<Rf::NodeId, NexusSimNode *>                 mInProcNodes;
    std::unordered_map<Rf::NodeId, TxDoneCallback>                 mPendingExtTxDone;
    std::unordered_map<Rf::NodeId, EnergyScanDoneCallback>         mPendingExtScanDone;
};

Simulation::Simulation(const SimulationConfig &aConfig)
    : mConfig(aConfig)
    , mImpl(std::make_unique<Impl>(*this))
{
}

Simulation::~Simulation(void)
{
    if (mImpl)
    {
        mImpl->mCore.StopPcap();
        mImpl->CancelAllClosures();
        mImpl->mPendingExtTxDone.clear();
        mImpl->mPendingExtScanDone.clear();
        for (auto &pair : mImpl->mInProcNodes)
        {
            pair.second->DetachNexusNode();
        }
        mImpl->mInProcNodes.clear();
    }
    mNodes.clear();
    mNodeConfigs.clear();
    mNetFabric.Clear();
    mImpl.reset();
}

void Simulation::Reset(std::optional<uint64_t> aSeed)
{
    mImpl->CancelAllClosures();
    mImpl->mPendingExtTxDone.clear();
    mImpl->mPendingExtScanDone.clear();
    for (auto &pair : mImpl->mInProcNodes)
    {
        pair.second->DetachNexusNode();
    }
    mImpl->mInProcNodes.clear();

    // Destroy SimNode wrappers BEFORE resetting Nexus::Core so RfSimNode
    // destructors cancel alarms and reap child processes cleanly.
    mNodes.clear();
    mNodeConfigs.clear();
    mNetFabric.Clear();
    mNextNodeId = 1;

    if (aSeed.has_value())
    {
        mConfig.mSeed = *aSeed;
    }

    mImpl->mCore.SetRandomSeed(mConfig.mSeed);
    mImpl->mCore.Reset();
    mImpl->mCore.GetRadioModel().SetPreset(ToNexusPreset(mConfig.mRfPreset));
    mImpl->mExternalPrng.Seed(mConfig.mSeed ^ kExternalPrngSalt);
}

void Simulation::SetRfPreset(Rf::RadioModelPreset aPreset)
{
    mConfig.mRfPreset = aPreset;
    mImpl->mCore.GetRadioModel().SetPreset(ToNexusPreset(aPreset));
}

Rf::RadioModelParams Simulation::GetRadioParams(void) const
{
    return FromNexusParams(mImpl->mCore.GetRadioModel().GetParams());
}

void Simulation::SetRadioParams(const Rf::RadioModelParams &aParams)
{
    mImpl->mCore.GetRadioModel().SetParams(ToNexusParams(aParams, mConfig.mRfPreset));
}

bool Simulation::IsTimedRadioMode(void) const { return mImpl->mCore.GetRadioModel().IsTimedMode(); }

uint64_t Simulation::GetNowUs(void) const { return mImpl->mCore.GetNowMicro64(); }

EventId Simulation::ScheduleAt(uint64_t aTargetUs, std::function<void(void)> aCallback)
{
    return mImpl->ScheduleAt(aTargetUs, std::move(aCallback));
}

EventId Simulation::ScheduleAfter(uint64_t aDelayUs, std::function<void(void)> aCallback)
{
    uint64_t nowUs  = mImpl->mCore.GetNowMicro64();
    uint64_t target = (aDelayUs > (std::numeric_limits<uint64_t>::max() - nowUs)) ? std::numeric_limits<uint64_t>::max()
                                                                                  : (nowUs + aDelayUs);

    return mImpl->ScheduleAt(target, std::move(aCallback));
}

void Simulation::CancelEvent(EventId aId) { mImpl->CancelEvent(aId); }

uint64_t Simulation::NextRandomU64(void) { return mImpl->mExternalPrng.NextU64(); }

Rf::NodeId Simulation::AllocateNodeId(Rf::NodeId aPreferredId)
{
    if (aPreferredId != Rf::kInvalidNodeId && mNodes.find(aPreferredId) == mNodes.end())
    {
        if (aPreferredId >= mNextNodeId)
        {
            mNextNodeId = aPreferredId + 1;
        }
        return aPreferredId;
    }

    while (mNodes.find(mNextNodeId) != mNodes.end())
    {
        mNextNodeId += 1;
    }

    return mNextNodeId++;
}

Rf::NodeId Simulation::AddInProcNodeWithId(Rf::NodeId aId, const NodeConfig &aConfig)
{
    ot::Nexus::Node *nexusNode = nullptr;

    if (mImpl->mCore.CreateNodeWithId(aId, nexusNode) != ot::kErrorNone || nexusNode == nullptr)
    {
        return Rf::kInvalidNodeId;
    }

    auto wrapper = std::make_unique<NexusSimNode>(*nexusNode, aConfig, mConfig);

    mImpl->mInProcNodes[aId] = wrapper.get();
    mNodeConfigs[aId]        = aConfig;
    mNodes.emplace(aId, std::move(wrapper));
    mImpl->mCore.AdvanceTimeUs(0);

    return aId;
}

Rf::NodeId Simulation::AddNode(const NodeConfig &aConfig)
{
    Rf::NodeId id = AllocateNodeId();

    return AddInProcNodeWithId(id, aConfig);
}

Rf::NodeId Simulation::RegisterExternalNode(std::unique_ptr<SimNode> aNode, const NodeConfig &aConfig)
{
    if (!aNode)
    {
        return Rf::kInvalidNodeId;
    }

    Rf::NodeId id = aNode->GetId();

    if (id == Rf::kInvalidNodeId || mNodes.find(id) != mNodes.end())
    {
        return Rf::kInvalidNodeId;
    }

    if (id >= mNextNodeId)
    {
        mNextNodeId = id + 1;
    }

    ot::Nexus::ExternalNodeConfig    extCfg;
    ot::Nexus::ExternalNodeCallbacks extCb;

    extCfg.mX          = static_cast<float>(aConfig.mPos.mX);
    extCfg.mY          = static_cast<float>(aConfig.mPos.mY);
    extCfg.mZ          = static_cast<float>(aConfig.mPos.mZ);
    extCfg.mRadioRange = static_cast<float>(aConfig.mRadioRange);
    extCfg.mChannel    = mConfig.mChannel;
    extCfg.mTxPower    = static_cast<int8_t>(Rf::kDefaultTxPowerDbm);
    extCfg.mRxOn       = false;
    extCfg.mPowered    = aNode->IsEnabled();

    extCb.mOnRadioRx        = &Impl::HandleExternalRadioRx;
    extCb.mOnRadioTxDone    = &Impl::HandleExternalRadioTxDone;
    extCb.mOnEnergyScanDone = &Impl::HandleExternalEnergyScanDone;
    extCb.mOnInfraIfRx      = &Impl::HandleExternalInfraIfRx;
    extCb.mContext          = mImpl.get();

    if (mImpl->mCore.RegisterExternalNodeWithId(id, extCfg, extCb) != ot::kErrorNone)
    {
        return Rf::kInvalidNodeId;
    }

    mNodeConfigs[id] = aConfig;
    mNodes.emplace(id, std::move(aNode));
    mImpl->mCore.GetKpiTracker().RecordRoleObservation(id, ToOtDeviceRole(mNodes[id]->GetSnapshot().mRole));
    mImpl->mCore.AdvanceTimeUs(0);

    return id;
}

bool Simulation::RemoveNode(Rf::NodeId aId)
{
    auto it = mNodes.find(aId);

    if (it == mNodes.end())
    {
        return false;
    }

    NodeKind kind = it->second->GetKind();

    mNetFabric.RemoveNode(aId, MakeTrelPeerCallback());
    mImpl->mPendingExtTxDone.erase(aId);
    mImpl->mPendingExtScanDone.erase(aId);

    if (kind == NodeKind::kInProc)
    {
        auto inIt = mImpl->mInProcNodes.find(aId);

        if (inIt != mImpl->mInProcNodes.end())
        {
            inIt->second->DetachNexusNode();
            mImpl->mInProcNodes.erase(inIt);
        }
        mNodeConfigs.erase(aId);
        mNodes.erase(it);
        (void)mImpl->mCore.RemoveNode(aId);
    }
    else
    {
        (void)mImpl->mCore.UnregisterExternalNode(aId);
        mNodeConfigs.erase(aId);
        mNodes.erase(it);
    }

    return true;
}

bool Simulation::MoveNode(Rf::NodeId aId, Rf::Position3D aPos)
{
    auto it = mNodes.find(aId);

    if (it == mNodes.end())
    {
        return false;
    }

    it->second->SetPosition(aPos);
    if (it->second->GetKind() == NodeKind::kExternal)
    {
        (void)mImpl->mCore.SetExternalNodePosition(aId, static_cast<float>(aPos.mX), static_cast<float>(aPos.mY),
                                                   static_cast<float>(aPos.mZ));
    }

    auto cit = mNodeConfigs.find(aId);

    if (cit != mNodeConfigs.end())
    {
        cit->second.mPos = aPos;
    }

    return true;
}

bool Simulation::SetNodeEnabled(Rf::NodeId aId, bool aEnabled)
{
    auto it = mNodes.find(aId);

    if (it == mNodes.end())
    {
        return false;
    }

    it->second->SetEnabled(aEnabled);
    if (it->second->GetKind() == NodeKind::kExternal)
    {
        if (!aEnabled)
        {
            mImpl->mPendingExtTxDone.erase(aId);
            mImpl->mPendingExtScanDone.erase(aId);
        }
        (void)mImpl->mCore.SetExternalNodePowered(aId, aEnabled);
    }

    return true;
}

std::string Simulation::ExecuteCli(Rf::NodeId aId, const std::string &aCommand)
{
    auto it = mNodes.find(aId);

    if (it == mNodes.end())
    {
        return "Error: node not found\n";
    }

    std::string out = it->second->ExecuteCli(aCommand);

    mImpl->mCore.AdvanceTimeUs(0);

    return out;
}

std::string Simulation::TakeCliOutput(Rf::NodeId aId)
{
    auto it = mNodes.find(aId);

    if (it == mNodes.end())
    {
        return "";
    }

    return it->second->TakeCliOutput();
}

std::optional<NodeSnapshot> Simulation::GetNodeSnapshot(Rf::NodeId aId) const
{
    auto it = mNodes.find(aId);

    if (it == mNodes.end())
    {
        return std::nullopt;
    }

    return it->second->GetSnapshot();
}

std::vector<NodeSnapshot> Simulation::GetAllNodeSnapshots(void) const
{
    std::vector<NodeSnapshot> snaps;

    snaps.reserve(mNodes.size());
    for (const auto &pair : mNodes)
    {
        snaps.push_back(pair.second->GetSnapshot());
    }

    return snaps;
}

SimNode *Simulation::GetNode(Rf::NodeId aId)
{
    auto it = mNodes.find(aId);

    return (it != mNodes.end()) ? it->second.get() : nullptr;
}

void Simulation::PollExternalNodes(void)
{
    std::vector<Rf::NodeId> ids;

    ids.reserve(mNodes.size());
    for (const auto &pair : mNodes)
    {
        if (pair.second->GetKind() == NodeKind::kExternal && pair.second->IsEnabled())
        {
            ids.push_back(pair.first);
        }
    }

    for (Rf::NodeId id : ids)
    {
        auto it = mNodes.find(id);

        if (it != mNodes.end() && it->second->IsEnabled())
        {
            it->second->PollExternal();
        }
    }

    mImpl->mCore.AdvanceTimeUs(0);
}

void Simulation::RecordExternalRolesToNexus(void)
{
    for (const auto &pair : mNodes)
    {
        if (pair.second->GetKind() == NodeKind::kExternal)
        {
            mImpl->mCore.GetKpiTracker().RecordRoleObservation(pair.first,
                                                               ToOtDeviceRole(pair.second->GetSnapshot().mRole));
        }
    }
}

void Simulation::AdvanceUs(uint64_t aDurationUs)
{
    PollExternalNodes();
    mImpl->mCore.AdvanceTimeUs(aDurationUs);
    RecordExternalRolesToNexus();
}

void Simulation::AdvanceSec(double aSeconds)
{
    if (aSeconds > 0.0)
    {
        uint64_t durUs = static_cast<uint64_t>(std::llround(aSeconds * 1e6));

        if (mConfig.mSpeed > 0.0)
        {
            AdvancePacedUs(durUs, mConfig.mSpeed);
        }
        else
        {
            AdvanceUs(durUs);
        }
    }
}

void Simulation::AdvancePacedUs(uint64_t aDurationUs, double aSpeed)
{
    if (aSpeed <= 0.0 || aDurationUs == 0)
    {
        AdvanceUs(aDurationUs);
        return;
    }

    auto     wallStart = std::chrono::steady_clock::now();
    uint64_t elapsed   = 0;

    while (elapsed < aDurationUs)
    {
        uint64_t stepUs = std::min(kPacedSliceUs, aDurationUs - elapsed);

        AdvanceUs(stepUs);
        elapsed += stepUs;

        double targetWallUs = static_cast<double>(elapsed) / aSpeed;
        auto   targetPoint  = wallStart + std::chrono::microseconds(static_cast<int64_t>(std::llround(targetWallUs)));
        auto   now          = std::chrono::steady_clock::now();

        if (targetPoint > now)
        {
            std::this_thread::sleep_until(targetPoint);
        }
    }
}

bool Simulation::StartPcapContained(const std::filesystem::path &aBaseDir, const std::string &aRequestedPath)
{
    std::filesystem::path resolved;

    if (!ResolveContainedPath(aBaseDir, aRequestedPath, resolved))
    {
        return false;
    }

    std::error_code       ec;
    std::filesystem::path parent = resolved.parent_path();

    if (!parent.empty())
    {
        std::filesystem::create_directories(parent, ec);
        if (ec)
        {
            return false;
        }
    }

    return mImpl->mCore.StartPcap(resolved.c_str()) == ot::kErrorNone;
}

void Simulation::StopPcap(void) { mImpl->mCore.StopPcap(); }

bool Simulation::IsPcapOpen(void) const { return mImpl->mCore.IsPcapOpen(); }

uint64_t Simulation::GetPcapFrameCount(void) const { return mImpl->mCore.GetPcapFrameCount(); }

KpiSummary Simulation::GetKpiSummary(void) const
{
    ot::Nexus::KpiSummary src = mImpl->mCore.GetKpiTracker().GetSummary(mImpl->mCore.GetNowMicro64());
    KpiSummary            dst;

    dst.mSimDurationUs           = src.mSimDurationUs;
    dst.mChannelUtilizationRatio = src.mChannelUtilizationRatio;
    dst.mTotal                   = FromNexusNodeKpi(src.mTotal);

    for (const auto &pair : src.mNodes)
    {
        dst.mNodes.emplace(pair.first, FromNexusNodeKpi(pair.second));
    }

    return dst;
}

nlohmann::json Simulation::GetKpiJson(void) const { return KpiSummaryToJson(GetKpiSummary()); }

bool Simulation::SaveKpiJsonContained(const std::filesystem::path &aBaseDir, const std::string &aRequestedPath) const
{
    return Core::SaveKpiJsonContained(aBaseDir, aRequestedPath, GetKpiSummary());
}

TopologySpec Simulation::ExportTopology(void) const
{
    TopologySpec spec;

    spec.mVersion     = 1;
    spec.mSeed        = mConfig.mSeed;
    spec.mRfPreset    = mConfig.mRfPreset;
    spec.mPanId       = mConfig.mPanId;
    spec.mChannel     = mConfig.mChannel;
    spec.mNetworkKey  = mConfig.mNetworkKey;
    spec.mRadioParams = GetRadioParams();

    for (const auto &pair : mNodes)
    {
        TopologyNodeSpec nodeSpec;
        NodeSnapshot     snap = pair.second->GetSnapshot();
        auto             cit  = mNodeConfigs.find(pair.first);

        nodeSpec.mId         = snap.mId;
        nodeSpec.mKind       = snap.mKind;
        nodeSpec.mPos        = snap.mPos;
        nodeSpec.mRadioRange = snap.mRadioRange;
        if (cit != mNodeConfigs.end())
        {
            nodeSpec.mType      = cit->second.mType;
            nodeSpec.mAutoStart = cit->second.mAutoStart;
        }
        spec.mNodes.push_back(std::move(nodeSpec));
    }

    return spec;
}

bool Simulation::LoadTopology(const TopologySpec &aSpec)
{
    mConfig.mSeed       = aSpec.mSeed;
    mConfig.mRfPreset   = aSpec.mRfPreset;
    mConfig.mPanId      = aSpec.mPanId;
    mConfig.mChannel    = aSpec.mChannel;
    mConfig.mNetworkKey = aSpec.mNetworkKey;

    Reset(aSpec.mSeed);

    if (aSpec.mRadioParams.has_value())
    {
        SetRadioParams(*aSpec.mRadioParams);
    }

    for (const auto &ns : aSpec.mNodes)
    {
        if (ns.mKind != NodeKind::kInProc)
        {
            continue;
        }

        NodeConfig cfg;

        cfg.mType       = ns.mType;
        cfg.mPos        = ns.mPos;
        cfg.mRadioRange = ns.mRadioRange;
        cfg.mAutoStart  = ns.mAutoStart;

        Rf::NodeId id = AllocateNodeId(ns.mId);

        if (AddInProcNodeWithId(id, cfg) == Rf::kInvalidNodeId)
        {
            return false;
        }

        for (const auto &cmd : ns.mInitCommands)
        {
            (void)ExecuteCli(id, cmd);
        }
    }

    return true;
}

NetFabric::TrelPeerCallback Simulation::MakeTrelPeerCallback(void)
{
    return [this](Rf::NodeId aTargetId, const TrelPeerRecord &aPeer, bool aRemoved) {
        (void)ScheduleAfter(0, [this, aTargetId, aPeer, aRemoved](void) {
            auto it = mNodes.find(aTargetId);

            if (it != mNodes.end() && it->second->IsEnabled())
            {
                it->second->OnTrelPeerChange(aPeer, aRemoved);
            }
        });
    };
}

void Simulation::RegisterTrelPeer(Rf::NodeId aNodeId, uint16_t aUdpPort, const std::vector<uint8_t> &aTxtData)
{
    mNetFabric.RegisterTrelPeer(aNodeId, aUdpPort, aTxtData, MakeTrelPeerCallback());
}

void Simulation::UnregisterTrelPeer(Rf::NodeId aNodeId)
{
    mNetFabric.UnregisterTrelPeer(aNodeId, MakeTrelPeerCallback());
}

void Simulation::JoinInfraIf(Rf::NodeId aNodeId)
{
    mNetFabric.JoinInfraIf(aNodeId);
    (void)mImpl->mCore.SetExternalNodeInfraIfEnabled(aNodeId, true);
}

void Simulation::LeaveInfraIf(Rf::NodeId aNodeId)
{
    mNetFabric.LeaveInfraIf(aNodeId);
    (void)mImpl->mCore.SetExternalNodeInfraIfEnabled(aNodeId, false);
}

void Simulation::SendTrelPacket(const NetPacket &aPacket)
{
    auto target = mNetFabric.ResolveTrelTarget(aPacket.mDstIp6, aPacket.mDstPort);

    if (!target.has_value())
    {
        return;
    }

    Rf::NodeId dstId = *target;
    NetPacket  pkt   = aPacket;

    if (pkt.mSrcIp6 == Ip6Addr{})
    {
        pkt.mSrcIp6 = NetFabric::MakeNodeBackboneIp6(pkt.mSrcNodeId);
    }

    (void)ScheduleAfter(mNetFabric.GetBackboneDelayUs(), [this, dstId, pkt = std::move(pkt)](void) {
        auto it = mNodes.find(dstId);

        if (it != mNodes.end() && it->second->IsEnabled())
        {
            it->second->OnTrelPacket(pkt);
        }
    });
}

void Simulation::SendInfraIfPacket(const NetPacket &aPacket)
{
    std::vector<uint8_t> ip6Packet;

    if (Impl::EncodeInfraIfIp6Packet(aPacket, ip6Packet))
    {
        if (mImpl->mCore.SubmitExternalInfraIfPacket(aPacket.mSrcNodeId, ip6Packet.data(),
                                                     static_cast<uint16_t>(ip6Packet.size())) == ot::kErrorNone)
        {
            return;
        }
    }

    std::vector<Rf::NodeId> targets = mNetFabric.ResolveInfraIfTargets(aPacket.mSrcNodeId, aPacket.mDstIp6);
    NetPacket               basePkt = aPacket;

    if (basePkt.mSrcIp6 == Ip6Addr{})
    {
        basePkt.mSrcIp6 = NetFabric::MakeNodeLinkLocalIp6(basePkt.mSrcNodeId);
    }

    for (Rf::NodeId dstId : targets)
    {
        (void)ScheduleAfter(mNetFabric.GetBackboneDelayUs(), [this, dstId, pkt = basePkt](void) {
            auto it = mNodes.find(dstId);

            if (it != mNodes.end() && it->second->IsEnabled())
            {
                it->second->OnInfraIfPacket(pkt);
            }
        });
    }
}

void Simulation::SendHostUdpPacket(const NetPacket &aPacket)
{
    std::vector<Rf::NodeId> targets =
        mNetFabric.ResolveHostUdpTargets(aPacket.mSrcNodeId, aPacket.mDstIp6, aPacket.mDstPort);
    NetPacket basePkt = aPacket;

    if (basePkt.mSrcIp6 == Ip6Addr{})
    {
        basePkt.mSrcIp6 = NetFabric::MakeNodeBackboneIp6(basePkt.mSrcNodeId);
    }

    for (Rf::NodeId dstId : targets)
    {
        (void)ScheduleAfter(mNetFabric.GetBackboneDelayUs(), [this, dstId, pkt = basePkt](void) {
            auto it = mNodes.find(dstId);

            if (it != mNodes.end() && it->second->IsEnabled())
            {
                it->second->OnHostUdpPacket(pkt);
            }
        });
    }
}

SimulationStats Simulation::GetStats(void) const
{
    SimulationStats       stats;
    std::set<uint32_t>    partitions;
    ot::Nexus::KpiSummary kpi = mImpl->mCore.GetKpiTracker().GetSummary(mImpl->mCore.GetNowMicro64());

    stats.mTxFrames = kpi.mTotal.mTxFrames;
    stats.mRxOk     = kpi.mTotal.mRxOk;
    stats.mRxFcsErr = kpi.mTotal.mRxFcsErr;

    for (const auto &pair : mNodes)
    {
        NodeSnapshot snap = pair.second->GetSnapshot();

        stats.mTotal += 1;
        switch (snap.mRole)
        {
        case DeviceRole::kDisabled:
            stats.mDisabled += 1;
            break;
        case DeviceRole::kDetached:
            stats.mDetached += 1;
            break;
        case DeviceRole::kChild:
            stats.mChildren += 1;
            partitions.insert(snap.mPartitionId);
            break;
        case DeviceRole::kRouter:
            stats.mRouters += 1;
            partitions.insert(snap.mPartitionId);
            break;
        case DeviceRole::kLeader:
            stats.mLeaders += 1;
            partitions.insert(snap.mPartitionId);
            break;
        }
    }

    stats.mPartitions = static_cast<uint32_t>(partitions.size());

    return stats;
}

bool Simulation::UpdateExternalRadioState(Rf::NodeId aNodeId, Rf::ChannelId aChannel, int8_t aTxPowerDbm, bool aRxOn)
{
    return mImpl->mCore.SetExternalNodeRadioState(aNodeId, aChannel, aTxPowerDbm, aRxOn) == ot::kErrorNone;
}

void Simulation::StartRadioTx(Rf::NodeId      aSrcId,
                              const RawFrame &aTxFrame,
                              bool            aAckRequested,
                              bool            aCsmaCaEnabled,
                              int8_t          aCcaThresholdDbm,
                              Rf::DbValue     aTxPowerDbm,
                              TxDoneCallback  aOnTxDone)
{
    ot::Nexus::ExternalRadioTxRequest req;

    req.mPsdu          = aTxFrame.mPsdu.data();
    req.mLength        = static_cast<uint16_t>(aTxFrame.mPsdu.size());
    req.mChannel       = aTxFrame.mChannel;
    req.mTxPower       = ClampToInt8(aTxPowerDbm);
    req.mAckRequested  = aAckRequested;
    req.mCsmaCaEnabled = aCsmaCaEnabled;
    req.mCcaThreshold  = aCcaThresholdDbm;

    mImpl->mPendingExtTxDone[aSrcId] = std::move(aOnTxDone);

    ot::Error err = mImpl->mCore.SubmitExternalRadioTx(aSrcId, req);

    if (err != ot::kErrorNone)
    {
        auto           it = mImpl->mPendingExtTxDone.find(aSrcId);
        TxDoneCallback cb;

        if (it != mImpl->mPendingExtTxDone.end())
        {
            cb = std::move(it->second);
            mImpl->mPendingExtTxDone.erase(it);
        }

        if (cb)
        {
            uint8_t otErr = static_cast<uint8_t>(err);

            (void)ScheduleAfter(0, [cb = std::move(cb), otErr](void) { cb(std::nullopt, otErr); });
        }
    }
}

void Simulation::StartEnergyScan(Rf::NodeId             aNodeId,
                                 Rf::ChannelId          aChannel,
                                 uint64_t               aDurationUs,
                                 EnergyScanDoneCallback aOnScanDone)
{
    uint64_t durMs64 = (aDurationUs + 999ULL) / 1000ULL;
    uint16_t durMs   = static_cast<uint16_t>(std::clamp<uint64_t>(durMs64, 1ULL, 65535ULL));

    mImpl->mPendingExtScanDone[aNodeId] = std::move(aOnScanDone);

    ot::Error err = mImpl->mCore.StartExternalNodeEnergyScan(aNodeId, aChannel, durMs);

    if (err != ot::kErrorNone)
    {
        auto                   it = mImpl->mPendingExtScanDone.find(aNodeId);
        EnergyScanDoneCallback cb;

        if (it != mImpl->mPendingExtScanDone.end())
        {
            cb = std::move(it->second);
            mImpl->mPendingExtScanDone.erase(it);
        }

        if (cb)
        {
            (void)ScheduleAfter(1, [cb = std::move(cb)](void) { cb(Rf::kRssiInvalidInt8); });
        }
    }
}

} // namespace Core
} // namespace otns
