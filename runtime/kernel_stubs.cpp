// Auto-generated: every Xbox function the game imports that has no real implementation yet.
// Each one logs its first 3 calls (marked ??) and returns 0.
#include "runtime.h"

#define STUB(name) PPC_FUNC(__imp__##name) { g_lastImport = #name; LogImport(#name, ctx, false); ctx.r3.u64 = 0; }

STUB(ExRegisterTitleTerminateNotification)
STUB(KeLockL2)
STUB(KeUnlockL2)
STUB(KiApcNormalRoutineNop)
STUB(NetDll_WSACleanup)
STUB(NetDll_WSAStartup)
STUB(NetDll_XNetConnect)
STUB(NetDll_XNetCreateKey)
STUB(NetDll_XNetInAddrToString)
STUB(NetDll_XNetInAddrToXnAddr)
STUB(NetDll_XNetQosListen)
STUB(NetDll_XNetQosLookup)
STUB(NetDll_XNetQosRelease)
STUB(NetDll_XNetQosServiceLookup)
STUB(NetDll_XNetRandom)
STUB(NetDll_XNetRegisterKey)
STUB(NetDll_XNetServerToInAddr)
STUB(NetDll_XNetStartup)
STUB(NetDll_XNetUnregisterInAddr)
STUB(NetDll_XNetUnregisterKey)
STUB(NetDll_XNetXnAddrToInAddr)
STUB(NetDll_bind)
STUB(NetDll_getsockopt)
STUB(NetDll_ioctlsocket)
STUB(NetDll_listen)
STUB(NetDll_setsockopt)
STUB(NetDll_shutdown)
STUB(ObCreateSymbolicLink)
STUB(ObDeleteSymbolicLink)
STUB(RtlCaptureContext)
STUB(RtlFreeAnsiString)
STUB(RtlImageXexHeaderField)
STUB(RtlMultiByteToUnicodeN)
STUB(RtlRaiseException)
STUB(RtlTimeFieldsToTime)
STUB(RtlTimeToTimeFields)
STUB(RtlUnicodeStringToAnsiString)
STUB(RtlUnicodeToMultiByteN)
STUB(RtlUnwind)
STUB(VdInitializeScalerCommandBuffer)
STUB(XCustomGetLastActionPress)
STUB(XCustomSetAction)
STUB(XMsgCancelIORequest)
STUB(XMsgStartIORequest)
STUB(XMsgStartIORequestEx)
STUB(XNetLogonGetTitleID)
STUB(XNotifyPositionUI)
STUB(XamContentClose)
STUB(XamContentCreate)
STUB(XamContentCreateEnumerator)
STUB(XamContentDelete)
STUB(XamContentGetCreator)
STUB(XamContentGetDeviceData)
STUB(XamContentGetDeviceState)
STUB(XamCreateEnumeratorHandle)
STUB(XamEnumerate)
STUB(XamGetExecutionId)
STUB(XamGetPrivateEnumStructureFromHandle)
STUB(XamGetSystemVersion)
STUB(XamLoaderGetLaunchData)
STUB(XamLoaderGetLaunchDataSize)
STUB(XamLoaderSetLaunchData)
STUB(XamSessionCreateHandle)
STUB(XamSessionRefObjByHandle)
STUB(XamShowAchievementsUI)
STUB(XamShowDeviceSelectorUI)
STUB(XamShowDirtyDiscErrorUI)
STUB(XamShowFriendsUI)
STUB(XamShowGamerCardUIForXUID)
STUB(XamShowKeyboardUI)
STUB(XamShowMarketplaceUI)
STUB(XamShowMessageBoxUIEx)
STUB(XamShowMessageComposeUI)
STUB(XamShowPlayerReviewUI)
STUB(XamShowSigninUI)
STUB(XamUserAreUsersFriends)
STUB(XamUserCheckPrivilege)
STUB(XamUserCreateAchievementEnumerator)
STUB(XamUserCreateStatsEnumerator)
STUB(XamUserGetName)
STUB(XamUserGetXUID)
STUB(XamUserReadProfileSettings)
STUB(XamUserWriteProfileSettings)
STUB(XamVoiceClose)
STUB(XamVoiceCreate)
STUB(XamVoiceHeadsetPresent)
STUB(XamVoiceSubmitPacket)
STUB(XexGetModuleHandle)
STUB(XexGetProcedureAddress)

// XAM in-process messages (app id, message, buffer, buffer length). The music player (app 0xFA, "XMP") is the one that
// matters: before a cutscene the game takes over playback and polls XMPGetStatus until the player reports a state, so a
// stub that never writes the state leaves it waiting forever (stuck intro-cutscene loading screen). Modelled on Xenia's
// xmp_app: the player is always idle with no title playlist; everything else succeeds.
#include <set>
#include <mutex>
#include <atomic>
static uint32_t g_xmpState = 0;          // 0 idle, 1 playing, 2 paused
static float g_xmpVolume = 1.0f;
PPC_FUNC(__imp__XMsgInProcessCall)
{
    g_lastImport = "XMsgInProcessCall"; LogImport("XMsgInProcessCall", ctx, true);
    uint32_t app = ctx.r3.u32, msg = ctx.r4.u32, buf = ctx.r5.u32;
    {
        static std::mutex m; static std::set<uint64_t> seen;
        std::lock_guard<std::mutex> lk(m);
        if (seen.insert((uint64_t)app << 32 | msg).second)
            Log("   XMsgInProcessCall: app %02X message %08X (buffer %08X, %u bytes)\n", app, msg, buf, ctx.r6.u32);
    }
    {   // diagnostics: every 300th call, what is being asked (the stuck cutscene loading screen polls this ~30/s)
        static std::atomic<uint32_t> n{0};
        uint32_t k = ++n;
        if (k % 300 == 0)
            Log("   XMsgInProcessCall #%u: app %02X message %08X buffer %08X/%08X: %08X %08X %08X %08X, caller %08X\n", k, app, msg, buf, ctx.r6.u32,
                buf ? LD32(buf) : 0, buf ? LD32(buf + 4) : 0, buf ? LD32(buf + 8) : 0, buf ? LD32(buf + 12) : 0, (uint32_t)ctx.lr);
    }
    if (app == 0xFA && buf)
    {
        switch (msg)
        {
        case 0x00070003: g_xmpState = 1; break;                                  // XMPContinue
        case 0x00070004: g_xmpState = 0; break;                                  // XMPStop
        case 0x00070005: g_xmpState = 2; break;                                  // XMPPause
        case 0x00070009: if (LD32(buf + 4)) ST32(LD32(buf + 4), g_xmpState); break;   // XMPGetStatus {client, state*}
        case 0x0007000B:                                                         // XMPGetVolume {client, float*}
            if (LD32(buf + 4)) { uint32_t b; memcpy(&b, &g_xmpVolume, 4); ST32(LD32(buf + 4), b); } break;
        case 0x0007000C: { uint32_t b = LD32(buf + 4); memcpy(&g_xmpVolume, &b, 4); break; }   // XMPSetVolume {client, float}
        case 0x0007001B:                                                         // XMPGetPlaybackController {client, controller*, locked*}
            if (LD32(buf + 4)) ST32(LD32(buf + 4), 0);
            if (LD32(buf + 8)) ST32(LD32(buf + 8), 0);
            break;
        default: break;
        }
    }
    ctx.r3.u64 = 0;
}
