// SPDX-License-Identifier: MIT
#include "gameplay/OnlineNetworkFix.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <type_traits>

namespace ru::gameplay {
namespace {

// Verified ClientPresenceEntity startup Blaze sign-in bypass addresses in NFS14.exe v1.4.0.0 x64:
// - ClientPresenceEntity vtable: 0x14154C910 (slot[0] = 0x14085E470 getType -> ClassInfo 0x141FAB080, slot[5] @ 0x14154C938 = 0x14085CA70 event)
// - Native SkipSignIn (0x018A8B10) handler inside ClientPresenceEntity::event: 0x14085CC2A..0x14085CC5A (48 bytes)
// - OnlineManager::getInstance = 0x140842B30, OnlineManager::onSkipSignIn = 0x1408546B0
constexpr uintptr_t kVtableClientPresence          = 0x14154C910ULL;
constexpr uintptr_t kVtableSlotClientPresenceEvent = 0x14154C938ULL;
constexpr uintptr_t kExpectedClientPresenceGetType = 0x14085E470ULL;
constexpr uintptr_t kExpectedClientPresenceEvent   = 0x14085CA70ULL;
constexpr uintptr_t kAddrClientPresenceSkipBlock   = 0x14085CC2AULL;
constexpr uintptr_t kAddrGetOnlineManager          = 0x140842B30ULL;
constexpr uintptr_t kAddrOnlineManagerOnSkipSignIn = 0x1408546B0ULL;
constexpr uintptr_t kAddrEntityFireEvent           = 0x140240550ULL;
using FnEntityFireEvent = void(__fastcall*)(void* self, void* entityBus, const void* data, uint32_t eventId);

constexpr uint32_t kEventIdBootSignIn      = 0xC7C3EA71U; // "SignIn" (FrontEnd auto-boot only; Hideout menu uses 0x83CE4262 "SignInMenu")
constexpr uint32_t kEventIdSignInSucceeded = 0xB7EAD0D2U; // "SignInSucceeded" (destroys AttractScreen immediately & pulses layer7_dlccheck once)

// Verified NFS14.exe v1.4.0.0 x64 Blaze::QosManager::qosCallback (.pdata 0x140F42B70..0x140F42F36).
// At 0x140F42BAC, `or eax, 0x10` (83 C8 10) is a bitwise-OR typo for `test al, 0x10` (`if (flags & QOSAPI_STATFL_CONTACTED)`),
// making ZF always 0 and forcing QosApiStatus('extn') on failed/uncontacted probes, corrupting the cached external IP/port.
// `eax` is dead on both taken (0x140F42C58 reloads `[rsi+0x10]`) and fallthrough (0x140F42BC2 reloads `[rdx]`) paths.
constexpr uintptr_t kAddrBlazeQosCallback       = 0x140F42B70ULL;
constexpr uintptr_t kAddrBlazeQosCallbackEnd    = 0x140F42F36ULL;
constexpr uintptr_t kAddrBlazeQosCheckContext   = 0x140F42BA6ULL;
constexpr uintptr_t kAddrBlazeQosOrPatchSite    = 0x140F42BACULL;
constexpr uint8_t kSigBlazeQosCallback[16] = {
    0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60,
};
constexpr uint8_t kExpectedBlazeQosCheckContext[15] = {
    0x8B, 0x42, 0x10,                         // mov eax, dword ptr [rdx + 0x10]
    0x45, 0x33, 0xF6,                         // xor r14d, r14d
    0x83, 0xC8, 0x10,                         // or  eax, 0x10 (buggy bitwise OR)
    0x0F, 0x84, 0xA3, 0x00, 0x00, 0x00,       // je  0x140F42C58
};
constexpr uint8_t kExpectedBlazeQosOrBytes[3]   = { 0x83, 0xC8, 0x10 }; // or eax, 0x10
constexpr uint8_t kPatchedBlazeQosTestBytes[3]  = { 0xA8, 0x10, 0x90 }; // test al, 0x10; nop

// Verified NFS14.exe v1.4.0.0 x64 Blaze::Xml2Decoder::startElement (.pdata 0x140FA14C0..0x140FA1C33, NFS-CRIT-09).
// Xml2Decoder embeds a 32-entry mStateStack[32] (0x38B each at [xmlCallback+0x4B0]) and int32 mStateDepth at
// [xmlCallback+0xBB0]. startElement increments mStateDepth and writes mStateStack[mStateDepth] without bounds checks,
// overflowing past the 0xBE0B Xml2Decoder heap object on >= 32 nested XML tags.
constexpr uintptr_t kAddrBlazeXmlStartElement    = 0x140FA14C0ULL;
constexpr uintptr_t kAddrBlazeXmlStartElementEnd = 0x140FA1C33ULL;
constexpr uint8_t kSigBlazeXmlStartElement[16] = {
    0x48, 0x8B, 0xC4, 0x4C, 0x89, 0x48, 0x20, 0x4C,
    0x89, 0x40, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54,
};

// Verified NFS14.exe v1.4.0.0 x64 DirtySDK::QosApiParseFirewallResponse chunk2 (.pdata 0x140FDB0C0..0x140FDB126, NFS-CRIT-10).
// Parses <numinterfaces> into [req+0x1138] and loops writing 32-bit IPs (+0x113C) and 16-bit ports (+0x1144) into
// 2-element arrays inside the 0x1158B QosApiHttpRequest heap allocation without bounding numinterfaces to [0..2].
// Hook placed at branch target 0x140FDB0E6 (64B clear to 0x140FDB126) immediately after storing numinterfaces.
constexpr uintptr_t kAddrQosFwChunkBegin      = 0x140FDB0C0ULL;
constexpr uintptr_t kAddrQosFwChunkEnd        = 0x140FDB126ULL;
constexpr uintptr_t kAddrQosFwNumIfSite       = 0x140FDB0E6ULL;
constexpr uint8_t kSigQosFwNumIfSite[15] = {
    0x48, 0x8D, 0x15, 0x2B, 0x3E, 0x73, 0x00, // lea rdx, [rip + 0x733e2b]
    0x49, 0x8B, 0xCE,                         // mov rcx, r14
    0x48, 0x89, 0x74, 0x24, 0x68,             // mov qword ptr [rsp + 0x68], rsi
};

// Verified NFS14.exe v1.4.0.0 x64 Blaze::HttpProtocolUtil::getContentTypeFromMimeType (.pdata 0x140F9D7D0..0x140F9D890).
// At 0x140F9D829, `mov r8d, 0x17` compares 23 bytes against 17-byte "application/heat;" (0x141705A70); should be 0x11 (17).
constexpr uintptr_t kAddrBlazeMimeFnBegin    = 0x140F9D7D0ULL;
constexpr uintptr_t kAddrBlazeMimeFnEnd      = 0x140F9D890ULL;
constexpr uintptr_t kAddrBlazeMimeHeatCtx    = 0x140F9D822ULL;
constexpr uintptr_t kAddrBlazeMimeHeatLen    = 0x140F9D82BULL;
constexpr uint8_t kSigBlazeMimeFn[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0xD9, 0x48, 0x85, 0xC9, 0x0F, 0x84, 0xA3, 0x00,
};
constexpr uint8_t kExpectedBlazeMimeHeatCtx[16] = {
    0x48, 0x8D, 0x15, 0x47, 0x82, 0x76, 0x00, // lea rdx, [rip + 0x768247] ("application/heat;")
    0x41, 0xB8, 0x17, 0x00, 0x00, 0x00,       // mov r8d, 0x17 (typo for 0x11)
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
};
constexpr uint8_t kExpectedBlazeMimeLenByte[1] = { 0x17 };
constexpr uint8_t kPatchedBlazeMimeLenByte[1]  = { 0x11 };

// Verified NFS14.exe v1.4.0.0 x64 EA::XML::XmlReader hang & crash sites:
// - ParseProcessingInstruction (.pdata 0x1410FFE28..0x1411000F6):
//   - 0x1410FFE70 (115B clear): EOF inside `<?xml ... ?>` loops forever because IsNameStartChar(-1)==0 -> SkipWS -> jmp loop
//   - 0x1410FFEF8 (49B clear): missing '=' jumps to 0x1411000B9 (SkipWS -> jmp loop without advancing)
//   - 0x1410FFF15 (20B clear): missing quote jumps to 0x1411000B1 (SkipWS -> jmp loop without advancing)
// - ParseDoctype internal subset (.pdata 0x1410FF1C9..0x1410FF3A6):
//   - 0x1410FF1C9 (23B clear): unexpected char != '<' && != ']' loops back to 0x1410FF170 forever
// - CreateInputStream (.pdata 0x1410FE619..0x1410FE69F) & PushInputBuffer (.pdata 0x141100430..0x1411004D6):
//   - 0x1410FE640 (20B clear): unchecked Alloc() NULL passed to memcpy
//   - 0x141100488 (26B clear): unsupported encoding (0x2A7C0004) returns non-NULL stream with uninit mDecoderFn (+0x10)
constexpr uintptr_t kAddrXmlPiBegin         = 0x1410FFE28ULL;
constexpr uintptr_t kAddrXmlPiEnd           = 0x1411000F6ULL;
constexpr uintptr_t kAddrXmlPiLoopEofSite   = 0x1410FFE70ULL;
constexpr uintptr_t kAddrXmlPiEqSite        = 0x1410FFEF8ULL;
constexpr uintptr_t kAddrXmlPiQuoteSite     = 0x1410FFF15ULL;
constexpr uintptr_t kAddrXmlPiFailExit      = 0x1411000D3ULL;

constexpr uintptr_t kAddrXmlDtdChunkBegin   = 0x1410FF1C9ULL;
constexpr uintptr_t kAddrXmlDtdChunkEnd     = 0x1410FF3A6ULL;
constexpr uintptr_t kAddrXmlDtdCloseSite    = 0x1410FF1C9ULL;
constexpr uintptr_t kAddrXmlDtdFailExit     = 0x1410FF1B2ULL;

constexpr uintptr_t kAddrXmlCreateChunkBegin = 0x1410FE619ULL;
constexpr uintptr_t kAddrXmlCreateChunkEnd   = 0x1410FE69FULL;
constexpr uintptr_t kAddrXmlCreateAllocSite  = 0x1410FE640ULL;
constexpr uintptr_t kAddrXmlCreateRetExit    = 0x1410FE6F6ULL;

constexpr uintptr_t kAddrXmlPushBegin        = 0x141100430ULL;
constexpr uintptr_t kAddrXmlPushEnd          = 0x1411004D6ULL;
constexpr uintptr_t kAddrXmlPushAfterCreate  = 0x141100488ULL;

constexpr uint8_t kSigXmlPiLoopEof[16] = {
    0x48, 0x63, 0x8B, 0xE0, 0x00, 0x00, 0x00, // movsxd rcx, [rbx+0xe0]
    0x83, 0xF9, 0x3F,                         // cmp ecx, 0x3f
    0x0F, 0x84, 0x85, 0x02, 0x00, 0x00,       // je 0x141100105
};
constexpr uint8_t kSigXmlPiEq[16] = {
    0x83, 0xBB, 0xE0, 0x00, 0x00, 0x00, 0x3D, // cmp dword ptr [rbx+0xe0], '='
    0x0F, 0x85, 0xB4, 0x01, 0x00, 0x00,       // jne 0x1411000b9
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
};
constexpr uint8_t kSigXmlPiQuote[14] = {
    0x8B, 0xBB, 0xE0, 0x00, 0x00, 0x00,       // mov edi, [rbx+0xe0]
    0x83, 0xFF, 0x22,                         // cmp edi, '"'
    0x74, 0x09,                               // je 0x1410fff29
    0x83, 0xFF, 0x27,                         // cmp edi, '\''
};
constexpr uint8_t kSigXmlDtdClose[15] = {
    0x83, 0xF8, 0x5D,                         // cmp eax, ']'
    0x75, 0xA2,                               // jne 0x1410ff170
    0x48, 0x8B, 0xCB,                         // mov rcx, rbx
    0xE8, 0x8A, 0x1B, 0x00, 0x00,             // call 0x141100d60
    0xC7, 0x83,                               // mov dword ptr [rbx+0xe8], 0xa
};
constexpr uint8_t kSigXmlCreateAlloc[14] = {
    0x4C, 0x8B, 0xC5,                         // mov r8, rbp
    0x49, 0x8B, 0xD6,                         // mov rdx, r14
    0x48, 0x8B, 0xC8,                         // mov rcx, rax
    0x48, 0x89, 0x43, 0x18,                   // mov [rbx+0x18], rax
    0xE8,                                     // call memcpy
};
constexpr uint8_t kSigXmlPushAfterCreate[15] = {
    0x48, 0x8B, 0xC8,                         // mov rcx, rax
    0x48, 0x85, 0xC0,                         // test rax, rax
    0x75, 0x12,                               // jne 0x1411004a2
    0x39, 0x43, 0x0C,                         // cmp [rbx+0xc], eax
    0x75, 0x3B,                               // jne 0x1411004d0
    0xC7, 0x43,                               // mov dword ptr [rbx+0xc], 0x2a7c0003
};

// Verified NFS14.exe v1.4.0.0 x64 DIME & OriginRichPresenceManager sites:
// - DIME::DimeManager::enqueueEvent (.pdata 0x140FBEA20..0x140FBEB44): unchecked alloc NULL + leaks event when DimeEventQueue::push (0x140FBF110) returns -1.
// - DIME::DimeDisconnectedState::handleEvent (.pdata 0x140FBDDC0..0x140FBDEA4): polls Origin every 101 raw ticks (2x-8x too fast above 30 FPS).
// - OriginRichPresenceManager::update (.pdata 0x14079C810..0x14079C8DF): stale _time64() timestamp at 0x14079C85A..0x14079C89C collapses 60s throttle & stalls on backward NTP steps.
constexpr uintptr_t kAddrDimeEnqueueBegin     = 0x140FBEA20ULL;
constexpr uintptr_t kAddrDimeEnqueueEnd       = 0x140FBEB44ULL;
constexpr uintptr_t kAddrDimeQueuePushBegin   = 0x140FBF110ULL;
constexpr uintptr_t kAddrDimeQueuePushEnd     = 0x140FBF1AAULL;
constexpr uintptr_t kAddrDimeDisconnBegin     = 0x140FBDDC0ULL;
constexpr uintptr_t kAddrDimeDisconnEnd       = 0x140FBDEA4ULL;
constexpr uintptr_t kAddrOriginRpUpdateBegin  = 0x14079C810ULL;
constexpr uintptr_t kAddrOriginRpUpdateEnd    = 0x14079C8DFULL;
constexpr uintptr_t kAddrOriginRpCooldownSite = 0x14079C85AULL;
constexpr uintptr_t kAddrOriginRpDirtyCheck   = 0x14079C89CULL;

constexpr uint8_t kSigDimeEnqueue[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,
    0x48, 0x89, 0x6C, 0x24, 0x10,
    0x48, 0x89, 0x74, 0x24, 0x18,
    0x57,
};
constexpr uint8_t kSigDimeDisconn[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,
    0x57,
    0x48, 0x83, 0xEC, 0x20,
    0x44, 0x8B, 0x42, 0x08,
    0x48, 0x8B,
};
constexpr uint8_t kSigOriginRpCooldown[15] = {
    0x48, 0x83, 0xBF, 0x10, 0x01, 0x00, 0x00, 0x00, // cmp qword ptr [rdi + 0x110], 0
    0x7E, 0x38,                                     // jle 0x14079c89c
    0x48, 0x8D, 0x4C, 0x24, 0x40,                   // lea rcx, [rsp + 0x40]
};
constexpr uintptr_t kAddrInputCacheGetLevel       = 0x14028AB50ULL; // InputManager::getLevel on BorderInputNode (+0x70 = concept array, +0x08 = InputCache*)

constexpr size_t kOffEventId = 0x08;

struct EntityEventView {
    void*    vtable;  // +0x00
    uint32_t eventId; // +0x08 (verified @ 0x14085CA97: mov r8d, dword ptr [rbx + 8])
};
static_assert(offsetof(EntityEventView, eventId) == 0x08, "Wrong EntityEventView::eventId offset!");

using FnEntityEvent              = void(__fastcall*)(void* self, const EntityEventView* ev);
using FnGetOnlineManager         = void*(__fastcall*)();
using FnOnlineManagerOnSkipSignIn = void(__fastcall*)(void* onlineMgr);
std::atomic<FnEntityEvent>        g_origClientPresenceEvent{nullptr};
std::atomic<uint32_t>             g_activePresenceCalls{0};

// EA::Json::JsonDomReader::CreateNode (.pdata 0x141058680..0x141058970):
// Default / invalid eventType cases (outside 2..12 and indices 6, 8, 9) jump
// to 0x141058722, allocate a 0x40-byte "EAJSON/JsonDomNode", then immediately
// return NULL at 0x141058905 without freeing it. Valid case 4 jumps directly
// to 0x141058729, so redirecting 0x141058722 -> 0x141058905 stops the leak.
constexpr uintptr_t kAddrJsonCreateNodeBegin = 0x141058680ULL;
constexpr uintptr_t kAddrJsonCreateNodeEnd   = 0x141058970ULL;
constexpr uintptr_t kAddrJsonCreateNodeLeak  = 0x141058722ULL;
constexpr uint8_t   kExpectedJsonCreateNodeLeak[7] = {
    0x4C, 0x8D, 0x05, 0x5F, 0xDA, 0x70, 0x00, // lea r8, [rip + 0x70DA5F]
};
constexpr uint8_t   kPatchedJsonCreateNodeJump[7] = {
    0xE9, 0xDE, 0x01, 0x00, 0x00, 0x90, 0x90, // jmp 0x141058905; nop; nop
};

std::atomic<bool>                g_blazeQosPatchApplied{false};
std::atomic<bool>                g_blazeMimePatchApplied{false};
std::atomic<bool>                g_jsonCreateNodePatchApplied{false};
std::atomic<uint32_t>            g_activeOnlineSecCalls{0u};
std::atomic<uint32_t>            g_xmlDepthOverflowCount{0u};
std::atomic<uint32_t>            g_qosNumIfClampCount{0u};
ru::NoDestruct<SafetyHookInline> g_blazeXmlStartElementHook{};
ru::NoDestruct<SafetyHookMid>    g_qosFwNumIfHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPiLoopEofHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPiEqHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPiQuoteHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlDtdCloseHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlCreateAllocHook{};
ru::NoDestruct<SafetyHookMid>    g_xmlPushAfterCreateHook{};
ru::NoDestruct<SafetyHookInline> g_dimeEnqueueHook{};
ru::NoDestruct<SafetyHookInline> g_dimeDisconnHook{};
ru::NoDestruct<SafetyHookMid>    g_originRpCooldownHook{};

std::atomic<uint64_t> g_dimeLastReconnectPollMs{0ULL};
std::atomic<uint64_t> g_originRpCooldownEndMs{0ULL};
std::atomic<bool>     g_originRpCooldownActive{false};
std::atomic<uint32_t> g_dimeQueueOverflowFreeCount{0u};

void __fastcall Hooked_BlazeXml2StartElement(
    void* xmlCallback,
    const char* name,
    size_t nameLen,
    const void* attrs,
    size_t attrCount) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t depth = 0;
    if (xmlCallback &&
        ru::seh::SafeReadI32(reinterpret_cast<uintptr_t>(xmlCallback) + 0xBB0ULL, depth) &&
        (depth < 0 || depth >= 31)) {
        const uintptr_t cbAddr = reinterpret_cast<uintptr_t>(xmlCallback);
        int32_t errCount = 0;
        if (ru::seh::SafeReadI32(cbAddr - 0x10ULL, errCount)) {
            (void)ru::seh::WriteFieldSafeNoProtect<int32_t>(cbAddr - 0x10ULL, errCount + 1);
        }
        int32_t errCode = 0;
        if (ru::seh::SafeReadI32(cbAddr - 0x08ULL, errCode) && errCode == 0) {
            (void)ru::seh::WriteFieldSafeNoProtect<int32_t>(cbAddr - 0x08ULL, 0x40010000);
        }
        const uint32_t n = g_xmlDepthOverflowCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 4u) {
            log::Warn("OnlineNetworkFix: Blaze::Xml2Decoder::startElement rejected nesting depth %d (max 30, #%u).", depth, n);
        }
        return;
    }
    g_blazeXmlStartElementHook->call<void>(xmlCallback, name, nameLen, attrs, attrCount);
}

void OnQosApiFirewallNumInterfacesMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    const uintptr_t qosApi = ctx.rdi;
    uintptr_t req = 0;
    int32_t numIf = 0;
    if (!qosApi ||
        !ru::seh::SafeReadPtr(qosApi + 0x128ULL, req) || !req ||
        !ru::seh::SafeReadI32(req + 0x1138ULL, numIf)) {
        return;
    }
    if (numIf < 0 || numIf > 2) {
        const uint32_t clamped = (numIf < 0) ? 0u : 2u;
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(req + 0x1138ULL, clamped);
        const uint32_t n = g_qosNumIfClampCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 4u) {
            log::Warn("OnlineNetworkFix: DirtySDK::QosApiParseFirewallResponse clamped numinterfaces %d -> %u (#%u).",
                      numIf, clamped, n);
        }
    }
}

void FreeXmlReaderAlloc(uintptr_t reader, uintptr_t ptr) noexcept {
    if (!reader || !ptr) {
        return;
    }
    uintptr_t alloc = 0;
    uintptr_t vtable = 0;
    uintptr_t freeFn = 0;
    if (!ru::seh::SafeReadPtr(reader, alloc) || !alloc ||
        !ru::seh::SafeReadPtr(alloc, vtable) || !vtable ||
        !ru::seh::SafeReadPtr(vtable + 0x18ULL, freeFn) || !freeFn) {
        return;
    }
    using FnCoreAllocFree = void(__fastcall*)(void* allocObj, void* block, size_t size);
    reinterpret_cast<FnCoreAllocFree>(freeFn)(reinterpret_cast<void*>(alloc), reinterpret_cast<void*>(ptr), 0u);
}

void SetXmlReaderErrorIfZero(uintptr_t reader, uint32_t code) noexcept {
    uint32_t cur = 0u;
    if (reader && ru::seh::SafeReadU32(reader + 0x0CULL, cur) && cur == 0u) {
        (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(reader + 0x0CULL, code);
    }
}

void OnXmlPiLoopEofMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t ch = 0;
    if (ctx.rbx && ru::seh::SafeReadI32(ctx.rbx + 0xE0ULL, ch) && ch < 0) {
        SetXmlReaderErrorIfZero(ctx.rbx, 0x2A7C000Au); // kErrorIncompleteToken / EOF
        ctx.rip = kAddrXmlPiFailExit;
    }
}

void OnXmlPiEqMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t ch = 0;
    if (ctx.rbx && ru::seh::SafeReadI32(ctx.rbx + 0xE0ULL, ch) && ch != 0x3D) {
        SetXmlReaderErrorIfZero(ctx.rbx, (ch < 0) ? 0x2A7C000Au : 0x2A7C0008u);
        ctx.rip = kAddrXmlPiFailExit;
    }
}

void OnXmlPiQuoteMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    int32_t ch = 0;
    if (ctx.rbx && ru::seh::SafeReadI32(ctx.rbx + 0xE0ULL, ch) && ch != 0x22 && ch != 0x27) {
        SetXmlReaderErrorIfZero(ctx.rbx, (ch < 0) ? 0x2A7C000Au : 0x2A7C0008u);
        ctx.rip = kAddrXmlPiFailExit;
    }
}

void OnXmlDtdCloseMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (static_cast<int32_t>(ctx.rax) != 0x5D) {
        SetXmlReaderErrorIfZero(ctx.rbx, 0x2A7C0008u);
        ctx.rip = kAddrXmlDtdFailExit;
    }
}

void OnXmlCreateAllocMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (ctx.rax != 0ULL) {
        return;
    }
    // Alloc() failed before memcpy: free stream object, restore saved r15 ([orig_rsp+0x40]), return NULL.
    // SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
    constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);
    SetXmlReaderErrorIfZero(ctx.rdi, 0x2A7C0003u); // kErrorOutOfMemory
    FreeXmlReaderAlloc(ctx.rdi, ctx.rbx);
    uintptr_t savedR15 = 0;
    if (ru::seh::SafeReadPtr(ctx.rsp + kSafetyHookMidRspShift + 0x40ULL, savedR15)) {
        ctx.r15 = savedR15;
    }
    ctx.rax = 0ULL;
    ctx.rip = kAddrXmlCreateRetExit;
}

void OnXmlPushAfterCreateMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (ctx.rax == 0ULL || ctx.rbx == 0ULL) {
        return;
    }
    uint32_t errCode = 0u;
    if (!ru::seh::SafeReadU32(ctx.rbx + 0x0CULL, errCode) || errCode != 0x2A7C0004u) {
        return;
    }
    // CreateInputStream returned a non-NULL stream with uninitialized mDecoderFn (+0x10) on unsupported encoding.
    const uintptr_t stream = ctx.rax;
    uint8_t ownsBuf = 0u;
    uintptr_t bufPtr = 0;
    if (ru::seh::SafeReadU8(stream + 0x38ULL, ownsBuf) && ownsBuf != 0u &&
        ru::seh::SafeReadPtr(stream + 0x18ULL, bufPtr) && bufPtr != 0) {
        FreeXmlReaderAlloc(ctx.rbx, bufPtr);
    }
    FreeXmlReaderAlloc(ctx.rbx, stream);
    ctx.rax = 0ULL;
}

size_t GetDimeEventByteSize(uint32_t eventId) noexcept {
    if (eventId > 0x1Eu) {
        return 0u;
    }
    switch (eventId) {
        case 0u:
            return 0x30u;
        case 1u:
        case 9u:
        case 0xEu:
        case 0x11u:
        case 0x18u:
        case 0x19u:
        case 0x1Eu:
            return 0x20u;
        case 0xBu:
        case 0x14u:
            return 0x38u;
        default:
            return 0x18u;
    }
}

int32_t __fastcall Hooked_DimeEnqueueEvent(void* dimeMgr, const void* evtSrc) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    if (!dimeMgr || !evtSrc) {
        return -1;
    }

    uint32_t eventId = 0u;
    uintptr_t adapter = 0;
    uintptr_t adapterVt = 0;
    uintptr_t getAllocFn = 0;
    if (!ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(evtSrc) + 0x08ULL, eventId) ||
        !ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(dimeMgr) + 0x08ULL, adapter) || !adapter ||
        !ru::seh::SafeReadPtr(adapter, adapterVt) || !adapterVt ||
        !ru::seh::SafeReadPtr(adapterVt, getAllocFn) || !getAllocFn) {
        return -1;
    }

    const size_t evtSize = GetDimeEventByteSize(eventId);
    using FnGetAlloc = void*(__fastcall*)(void* adapterObj, uint32_t flags);
    void* const alloc = reinterpret_cast<FnGetAlloc>(getAllocFn)(reinterpret_cast<void*>(adapter), 0u);
    if (!alloc) {
        return -1;
    }

    uintptr_t allocVt = 0;
    uintptr_t allocFn = 0;
    uintptr_t freeFn  = 0;
    if (!ru::seh::SafeReadPtr(reinterpret_cast<uintptr_t>(alloc), allocVt) || !allocVt ||
        !ru::seh::SafeReadPtr(allocVt + 0x10ULL, allocFn) || !allocFn ||
        !ru::seh::SafeReadPtr(allocVt + 0x18ULL, freeFn) || !freeFn) {
        return -1;
    }

    using FnCoreAlloc = void*(__fastcall*)(void* allocObj, size_t size, const char* name, uint32_t flags);
    using FnCoreFree  = void(__fastcall*)(void* allocObj, void* block, size_t size);
    void* const copy = reinterpret_cast<FnCoreAlloc>(allocFn)(alloc, evtSize, nullptr, 0u);
    if (!copy) {
        return -1;
    }

    if (evtSize > 0u) {
        std::memcpy(copy, evtSrc, evtSize);
    }

    using FnDimeQueuePush = int32_t(__fastcall*)(void* queueObj, void* evtPtr);
    void* const queueObj = reinterpret_cast<uint8_t*>(dimeMgr) + 0x1D8ULL;
    const int32_t pushRes = reinterpret_cast<FnDimeQueuePush>(kAddrDimeQueuePushBegin)(queueObj, copy);
    if (pushRes != 0) {
        reinterpret_cast<FnCoreFree>(freeFn)(alloc, copy, 0u);
        const uint32_t n = g_dimeQueueOverflowFreeCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (n <= 4u) {
            log::Warn("OnlineNetworkFix: DIME::DimeManager::enqueueEvent freed dropped event (id=%u, queue full, #%u).",
                      eventId, n);
        }
    }
    return pushRes;
}

uint64_t __fastcall Hooked_DimeDisconnectedHandleEvent(void* state, void* evt) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    constexpr uint64_t kVanillaReconnectIntervalMs = 3367ULL; // 101 ticks @ 30 Hz

    uint32_t eventId = 0u;
    if (state && evt && ru::seh::SafeReadU32(reinterpret_cast<uintptr_t>(evt) + 0x08ULL, eventId)) {
        const uintptr_t stateAddr = reinterpret_cast<uintptr_t>(state);
        if (eventId == 2u || eventId == 0x19u) {
            g_dimeLastReconnectPollMs.store(0ULL, std::memory_order_relaxed);
        } else if (eventId == 5u) {
            uint8_t paused = 1u;
            if (ru::seh::SafeReadU8(stateAddr + 0x6CULL, paused) && paused == 0u) {
                const uint64_t nowMs  = GetTickCount64();
                const uint64_t lastMs = g_dimeLastReconnectPollMs.load(std::memory_order_relaxed);
                if (lastMs == 0ULL) {
                    g_dimeLastReconnectPollMs.store(nowMs, std::memory_order_relaxed);
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(stateAddr + 0x68ULL, 0u);
                    return 4ULL;
                }
                if (nowMs - lastMs < kVanillaReconnectIntervalMs) {
                    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(stateAddr + 0x68ULL, 0u);
                    return 4ULL;
                }
                g_dimeLastReconnectPollMs.store(nowMs, std::memory_order_relaxed);
                (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(stateAddr + 0x68ULL, 0x65u);
            }
        }
    }

    return g_dimeDisconnHook->call<uint64_t>(state, evt);
}

void OnOriginRichPresenceCooldownMid(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeOnlineSecCalls);
    const uintptr_t self = ctx.rdi;
    if (!self) {
        return;
    }

    uintptr_t rawCooldown = 0;
    if (!ru::seh::SafeReadPtr(self + 0x110ULL, rawCooldown)) {
        return;
    }
    const int64_t cooldownSec = static_cast<int64_t>(rawCooldown);
    const uint64_t nowMs      = GetTickCount64();

    if (cooldownSec == 0x3C && !g_originRpCooldownActive.load(std::memory_order_relaxed)) {
        // Vanilla just fired setPresence() and wrote 60s without refreshing m_lastTimestamp.
        // Arm a fresh monotonic 60s window and store sentinel 59 (< 0x3C) so we detect the next send.
        g_originRpCooldownEndMs.store(nowMs + 60000ULL, std::memory_order_relaxed);
        g_originRpCooldownActive.store(true, std::memory_order_relaxed);
        (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(self + 0x110ULL, 59);
    } else if (g_originRpCooldownActive.load(std::memory_order_relaxed)) {
        const uint64_t endMs = g_originRpCooldownEndMs.load(std::memory_order_relaxed);
        if (nowMs >= endMs) {
            g_originRpCooldownActive.store(false, std::memory_order_relaxed);
            (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(self + 0x110ULL, 0);
        } else {
            uint64_t remSec = (endMs - nowMs + 999ULL) / 1000ULL;
            if (remSec > 59ULL) {
                remSec = 59ULL;
            }
            (void)ru::seh::WriteFieldSafeNoProtect<int64_t>(self + 0x110ULL, static_cast<int64_t>(remSec));
        }
    }

    // Skip vanilla's wall-clock _time64() subtraction block completely and proceed to m_dirty check.
    ctx.rip = kAddrOriginRpDirtyCheck;
}


// ============================================================================
// Redirector-Aware Blaze Sign-In Detection (Zero Static Imports, Loader-Lock Safe)
// ============================================================================

constexpr wchar_t  kBlazeRedirectorHost[]    = L"gosredirector.ea.com";
constexpr uint16_t kBlazeRedirectorPort      = 42127u;
constexpr uint32_t kBlazeRedirectorPortNbo   =
    ((static_cast<uint32_t>(kBlazeRedirectorPort) & 0xFFu) << 8) |
    ((static_cast<uint32_t>(kBlazeRedirectorPort) >> 8) & 0xFFu);
static_assert(kBlazeRedirectorPortNbo == 0x8FA4u, "Unexpected NBO port for TCP 42127!");

struct RedirectorProbeContext {
    std::atomic<LONG> refCount{2}; // 1 held by subsystem + 1 held by submitted TP_WORK
    std::atomic<bool> cancelled{false};
    std::atomic<bool> finished{false};
};

SRWLOCK g_redirectorStateLock = SRWLOCK_INIT;
char    g_customRedirectorIp[64]{};
char    g_staleLoopbackIp[64]{};
std::atomic<bool>                    g_customRedirectorActive{false};
std::atomic<bool>                    g_staleLoopbackDetected{false};
std::atomic<bool>                    g_redirectorProbeStarted{false};
std::atomic<bool>                    g_redirectorProbeCompleted{false};
std::atomic<PTP_WORK>                g_redirectorProbeWork{nullptr};
std::atomic<RedirectorProbeContext*> g_redirectorProbeCtx{nullptr};

struct ScopedModuleHandle {
    HMODULE mod = nullptr;
    ~ScopedModuleHandle() noexcept {
        if (mod) {
            FreeLibrary(mod);
        }
    }
    ScopedModuleHandle() = default;
    ScopedModuleHandle(const ScopedModuleHandle&) = delete;
    ScopedModuleHandle& operator=(const ScopedModuleHandle&) = delete;
};

struct ScopedWsaSession {
    using FnWSACleanup = int(WSAAPI*)();
    FnWSACleanup cleanup = nullptr;
    bool         active  = false;
    ~ScopedWsaSession() noexcept {
        if (active && cleanup) {
            cleanup();
        }
    }
    ScopedWsaSession() = default;
    ScopedWsaSession(const ScopedWsaSession&) = delete;
    ScopedWsaSession& operator=(const ScopedWsaSession&) = delete;
};

struct ScopedAddrInfo {
    using FnFreeAddrInfoW = VOID(WSAAPI*)(PADDRINFOW);
    FnFreeAddrInfoW freeFn = nullptr;
    PADDRINFOW      head   = nullptr;
    ~ScopedAddrInfo() noexcept {
        if (head && freeFn) {
            freeFn(head);
        }
    }
    ScopedAddrInfo() = default;
    ScopedAddrInfo(const ScopedAddrInfo&) = delete;
    ScopedAddrInfo& operator=(const ScopedAddrInfo&) = delete;
};

struct ScopedHeapBuffer {
    uint8_t* data = nullptr;
    size_t   size = 0;
    ~ScopedHeapBuffer() noexcept {
        if (data) {
            HeapFree(GetProcessHeap(), 0, data);
        }
    }
    bool Allocate(size_t bytes) noexcept {
        if (data) {
            HeapFree(GetProcessHeap(), 0, data);
            data = nullptr;
            size = 0;
        }
        data = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, bytes));
        if (!data) {
            return false;
        }
        size = bytes;
        return true;
    }
    ScopedHeapBuffer() = default;
    ScopedHeapBuffer(const ScopedHeapBuffer&) = delete;
    ScopedHeapBuffer& operator=(const ScopedHeapBuffer&) = delete;
};

template <typename TableT, typename FnQuery>
bool QueryTcpTableBuffer(FnQuery fn, ScopedHeapBuffer& outBuf) noexcept {
    if (!fn) {
        return false;
    }
    ULONG size   = 0;
    ULONG status = fn(nullptr, &size, FALSE);
    if (status != ERROR_INSUFFICIENT_BUFFER) {
        return false;
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (size == 0 || size > (16u * 1024u * 1024u)) {
            return false;
        }
        if (!outBuf.Allocate(static_cast<size_t>(size))) {
            return false;
        }
        status = fn(reinterpret_cast<TableT*>(outBuf.data), &size, FALSE);
        if (status == NO_ERROR) {
            return outBuf.size >= offsetof(TableT, table);
        }
        if (status != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
        size += 4096u;
    }
    return false;
}

class TcpListenerChecker {
public:
    using FnGetTcpTable2  = ULONG(WINAPI*)(PMIB_TCPTABLE2, PULONG, BOOL);
    using FnGetTcp6Table2 = ULONG(WINAPI*)(PMIB_TCP6TABLE2, PULONG, BOOL);

    bool IsIpv4LoopbackListening() noexcept {
        return HasIpv4Tcp42127Listener(true);
    }

    bool IsIpv6LoopbackListening() noexcept {
        if (!EnsureLoaded()) {
            return false;
        }
        if (m_getTcp6Table2) {
            ScopedHeapBuffer buf;
            if (QueryTcpTableBuffer<MIB_TCP6TABLE2>(m_getTcp6Table2, buf)) {
                const auto*  table   = reinterpret_cast<const MIB_TCP6TABLE2*>(buf.data);
                const size_t maxRows = (buf.size - offsetof(MIB_TCP6TABLE2, table)) / sizeof(MIB_TCP6ROW2);
                const size_t count   = (std::min)(static_cast<size_t>(table->dwNumEntries), maxRows);

                for (size_t i = 0; i < count; ++i) {
                    const MIB_TCP6ROW2& row = table->table[i];
                    if (row.State != MIB_TCP_STATE_LISTEN) {
                        continue;
                    }
                    if ((row.dwLocalPort & 0xFFFFu) != kBlazeRedirectorPortNbo) {
                        continue;
                    }
                    if (IN6_IS_ADDR_UNSPECIFIED(&row.LocalAddr) ||
                        IN6_IS_ADDR_LOOPBACK(&row.LocalAddr)) {
                        return true;
                    }
                }
            }
        }

        // Also accept an IPv4 0.0.0.0:42127 wildcard/dual-stack listener when hosts resolves ::1.
        return HasIpv4Tcp42127Listener(false);
    }

private:
    bool HasIpv4Tcp42127Listener(bool allowLoopbackBind) noexcept {
        if (!EnsureLoaded() || !m_getTcpTable2) {
            return false;
        }
        ScopedHeapBuffer buf;
        if (!QueryTcpTableBuffer<MIB_TCPTABLE2>(m_getTcpTable2, buf)) {
            return false;
        }
        const auto*  table   = reinterpret_cast<const MIB_TCPTABLE2*>(buf.data);
        const size_t maxRows = (buf.size - offsetof(MIB_TCPTABLE2, table)) / sizeof(MIB_TCPROW2);
        const size_t count   = (std::min)(static_cast<size_t>(table->dwNumEntries), maxRows);

        for (size_t i = 0; i < count; ++i) {
            const MIB_TCPROW2& row = table->table[i];
            if (row.dwState != MIB_TCP_STATE_LISTEN) {
                continue;
            }
            if ((row.dwLocalPort & 0xFFFFu) != kBlazeRedirectorPortNbo) {
                continue;
            }
            const uint32_t addrNbo = row.dwLocalAddr;
            if (addrNbo == 0u) {
                return true;
            }
            if (allowLoopbackBind) {
                const uint32_t addrHost =
                    ((addrNbo & 0x000000FFu) << 24) |
                    ((addrNbo & 0x0000FF00u) << 8)  |
                    ((addrNbo & 0x00FF0000u) >> 8)  |
                    ((addrNbo & 0xFF000000u) >> 24);
                if ((addrHost & 0xFF000000u) == 0x7F000000u) {
                    return true;
                }
            }
        }
        return false;
    }
    bool EnsureLoaded() noexcept {
        if (m_probed) {
            return m_iphlpMod.mod != nullptr;
        }
        m_probed = true;
        m_iphlpMod.mod = LoadLibraryW(L"iphlpapi.dll");
        if (!m_iphlpMod.mod) {
            return false;
        }
        m_getTcpTable2 = reinterpret_cast<FnGetTcpTable2>(
            GetProcAddress(m_iphlpMod.mod, "GetTcpTable2"));
        m_getTcp6Table2 = reinterpret_cast<FnGetTcp6Table2>(
            GetProcAddress(m_iphlpMod.mod, "GetTcp6Table2"));
        return (m_getTcpTable2 != nullptr || m_getTcp6Table2 != nullptr);
    }

    ScopedModuleHandle m_iphlpMod{};
    FnGetTcpTable2     m_getTcpTable2  = nullptr;
    FnGetTcp6Table2    m_getTcp6Table2 = nullptr;
    bool               m_probed        = false;
};

void FormatIpv6Address(const IN6_ADDR& addr, char* outBuf, size_t outCap) noexcept {
    if (!outBuf || outCap == 0) {
        return;
    }
    if (IN6_IS_ADDR_LOOPBACK(&addr)) {
        std::snprintf(outBuf, outCap, "::1");
        return;
    }
    uint16_t words[8]{};
    for (size_t i = 0; i < 8; ++i) {
        words[i] = static_cast<uint16_t>(
            (static_cast<uint16_t>(addr.u.Byte[i * 2]) << 8) |
            static_cast<uint16_t>(addr.u.Byte[i * 2 + 1]));
    }
    std::snprintf(
        outBuf,
        outCap,
        "%x:%x:%x:%x:%x:%x:%x:%x",
        words[0], words[1], words[2], words[3],
        words[4], words[5], words[6], words[7]);
}

bool EvaluateIpv4Bytes(
    uint8_t b0,
    uint8_t b1,
    uint8_t b2,
    uint8_t b3,
    TcpListenerChecker& tcpChecker,
    char* activeIpOut,
    size_t activeIpCap,
    char* staleLoopbackOut,
    size_t staleLoopbackCap) noexcept {
    const uint32_t ipHost =
        (static_cast<uint32_t>(b0) << 24) |
        (static_cast<uint32_t>(b1) << 16) |
        (static_cast<uint32_t>(b2) << 8)  |
        static_cast<uint32_t>(b3);

    // Ignore 0.0.0.0 sinkholes, broadcast, and the dead official EA Blaze 159.153.0.0/16 subnet.
    if (ipHost == 0u || ipHost == 0xFFFFFFFFu || (ipHost & 0xFFFF0000u) == 0x9F990000u) {
        return false;
    }

    char ipStr[32]{};
    std::snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u", b0, b1, b2, b3);

    if ((ipHost & 0xFF000000u) == 0x7F000000u) {
        if (tcpChecker.IsIpv4LoopbackListening()) {
            std::snprintf(activeIpOut, activeIpCap, "%s", ipStr);
            return true;
        }
        if (staleLoopbackOut[0] == '\0') {
            std::snprintf(staleLoopbackOut, staleLoopbackCap, "%s", ipStr);
        }
        return false;
    }

    std::snprintf(activeIpOut, activeIpCap, "%s", ipStr);
    return true;
}

bool EvaluateAddrInfoNode(
    const ADDRINFOW* ai,
    TcpListenerChecker& tcpChecker,
    char* activeIpOut,
    size_t activeIpCap,
    char* staleLoopbackOut,
    size_t staleLoopbackCap) noexcept {
    if (!ai || !ai->ai_addr) {
        return false;
    }

    if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(ai->ai_addr);
        return EvaluateIpv4Bytes(
            sin->sin_addr.S_un.S_un_b.s_b1,
            sin->sin_addr.S_un.S_un_b.s_b2,
            sin->sin_addr.S_un.S_un_b.s_b3,
            sin->sin_addr.S_un.S_un_b.s_b4,
            tcpChecker,
            activeIpOut,
            activeIpCap,
            staleLoopbackOut,
            staleLoopbackCap);
    }

    if (ai->ai_family == AF_INET6 && ai->ai_addrlen >= sizeof(sockaddr_in6)) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(ai->ai_addr);
        if (IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr)) {
            return false;
        }

        // Unwrap IPv4-mapped IPv6 addresses (::ffff:a.b.c.d) through the IPv4 rules.
        const uint8_t* bytes = sin6->sin6_addr.u.Byte;
        bool isV4Mapped = (bytes[10] == 0xFFu && bytes[11] == 0xFFu);
        for (size_t i = 0; i < 10 && isV4Mapped; ++i) {
            if (bytes[i] != 0u) {
                isV4Mapped = false;
            }
        }
        if (isV4Mapped) {
            return EvaluateIpv4Bytes(
                bytes[12],
                bytes[13],
                bytes[14],
                bytes[15],
                tcpChecker,
                activeIpOut,
                activeIpCap,
                staleLoopbackOut,
                staleLoopbackCap);
        }

        if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) {
            if (tcpChecker.IsIpv6LoopbackListening()) {
                std::snprintf(activeIpOut, activeIpCap, "::1");
                return true;
            }
            if (staleLoopbackOut[0] == '\0') {
                std::snprintf(staleLoopbackOut, staleLoopbackCap, "::1");
            }
            return false;
        }

        FormatIpv6Address(sin6->sin6_addr, activeIpOut, activeIpCap);
        return true;
    }

    return false;
}

void ProbeCustomBlazeRedirector(const RedirectorProbeContext& ctx) noexcept {
    using FnWSAStartup  = int(WSAAPI*)(WORD, LPWSADATA);
    using FnGetAddrInfoW = INT(WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);

    ScopedModuleHandle ws2Mod;
    ws2Mod.mod = LoadLibraryW(L"ws2_32.dll");
    if (!ws2Mod.mod) {
        log::Debug("OnlineNetworkFix: failed to load ws2_32.dll dynamically (err=%lu).", GetLastError());
        return;
    }

    const auto fnWsaStartup = reinterpret_cast<FnWSAStartup>(
        GetProcAddress(ws2Mod.mod, "WSAStartup"));
    const auto fnWsaCleanup = reinterpret_cast<ScopedWsaSession::FnWSACleanup>(
        GetProcAddress(ws2Mod.mod, "WSACleanup"));
    const auto fnGetAddrInfoW = reinterpret_cast<FnGetAddrInfoW>(
        GetProcAddress(ws2Mod.mod, "GetAddrInfoW"));
    const auto fnFreeAddrInfoW = reinterpret_cast<ScopedAddrInfo::FnFreeAddrInfoW>(
        GetProcAddress(ws2Mod.mod, "FreeAddrInfoW"));

    if (!fnWsaStartup || !fnWsaCleanup || !fnGetAddrInfoW || !fnFreeAddrInfoW) {
        log::Debug("OnlineNetworkFix: failed to resolve ws2_32.dll exports.");
        return;
    }

    WSADATA wsaData{};
    const int wsaErr = fnWsaStartup(MAKEWORD(2, 2), &wsaData);
    if (wsaErr != 0) {
        log::Debug("OnlineNetworkFix: WSAStartup failed during redirector probe (err=%d).", wsaErr);
        return;
    }

    ScopedWsaSession wsaSession;
    wsaSession.cleanup = fnWsaCleanup;
    wsaSession.active  = true;

    if (ctx.cancelled.load(std::memory_order_acquire)) {
        return;
    }

    ADDRINFOW hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    ScopedAddrInfo addrResult;
    addrResult.freeFn = fnFreeAddrInfoW;
    const INT gaiRes = fnGetAddrInfoW(kBlazeRedirectorHost, nullptr, &hints, &addrResult.head);
    if (gaiRes != 0) {
        log::Debug("OnlineNetworkFix: GetAddrInfoW(gosredirector.ea.com) returned %d.", gaiRes);
        return;
    }

    if (ctx.cancelled.load(std::memory_order_acquire)) {
        return;
    }

    TcpListenerChecker tcpChecker;
    char activeIp[64]{};
    char staleLoopbackIp[64]{};
    bool foundActive = false;

    for (const ADDRINFOW* ai = addrResult.head; ai != nullptr; ai = ai->ai_next) {
        if (ctx.cancelled.load(std::memory_order_acquire)) {
            return;
        }
        if (EvaluateAddrInfoNode(
                ai,
                tcpChecker,
                activeIp,
                sizeof(activeIp),
                staleLoopbackIp,
                sizeof(staleLoopbackIp))) {
            foundActive = true;
            break;
        }
    }

    if (ctx.cancelled.load(std::memory_order_acquire)) {
        return;
    }

    if (foundActive) {
        AcquireSRWLockExclusive(&g_redirectorStateLock);
        std::snprintf(g_customRedirectorIp, sizeof(g_customRedirectorIp), "%s", activeIp);
        ReleaseSRWLockExclusive(&g_redirectorStateLock);
        g_staleLoopbackDetected.store(false, std::memory_order_release);
        g_customRedirectorActive.store(true, std::memory_order_release);
        log::Debug("OnlineNetworkFix: async probe found active custom Blaze redirector (%s).", activeIp);
    } else if (staleLoopbackIp[0] != '\0') {
        AcquireSRWLockExclusive(&g_redirectorStateLock);
        std::snprintf(g_staleLoopbackIp, sizeof(g_staleLoopbackIp), "%s", staleLoopbackIp);
        ReleaseSRWLockExclusive(&g_redirectorStateLock);
        g_staleLoopbackDetected.store(true, std::memory_order_release);
        log::Debug(
            "OnlineNetworkFix: async probe saw %s for gosredirector.ea.com with no TCP 42127 listener.",
            staleLoopbackIp);
    } else {
        log::Debug("OnlineNetworkFix: async probe found no active custom Blaze redirector for gosredirector.ea.com.");
    }
}

VOID CALLBACK DetectCustomRedirectorWorkCallback(
    PTP_CALLBACK_INSTANCE /*instance*/,
    PVOID context,
    PTP_WORK /*work*/) {
    auto* ctx = static_cast<RedirectorProbeContext*>(context);
    if (!ctx) {
        return;
    }

    if (!ctx->cancelled.load(std::memory_order_acquire)) {
        ProbeCustomBlazeRedirector(*ctx);
    }

    // Mark finished only after all LoadLibraryW / FreeLibrary / Winsock calls return so
    // ShutdownStartupPopupBypassHook never blocks on LdrpLoaderLock inside DllMain.
    ctx->finished.store(true, std::memory_order_release);
    g_redirectorProbeCompleted.store(true, std::memory_order_release);
    if (ctx->refCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
}


constexpr uintptr_t kIatSlotGethostbyname        = 0x1413AB050ULL; // NFS14.exe IAT slot for WS2_32.dll!gethostbyname
constexpr uintptr_t kThunkGethostbyname          = 0x140D0DEFCULL; // jmp qword ptr [rip + 0x69D14E] -> 0x1413AB050
using FnGetHostByName = hostent*(WSAAPI*)(const char* name);

std::atomic<FnGetHostByName> g_origGethostbyname{nullptr};
std::atomic<uint32_t>        g_activeDnsCalls{0};
std::atomic<bool>            g_loggedDnsRedirectOnce{false};
char                         g_configuredBlazeRedirector[256]{};

bool AsciiEqualsIgnoreCase(const char* a, size_t aLen, const char* b) noexcept {
    size_t i = 0;
    for (; i < aLen; ++i) {
        const char bc = b[i];
        if (bc == '\0') {
            return false;
        }
        unsigned char ac = static_cast<unsigned char>(a[i]);
        unsigned char uc = static_cast<unsigned char>(bc);
        if (ac >= 'A' && ac <= 'Z') {
            ac = static_cast<unsigned char>(ac + ('a' - 'A'));
        }
        if (uc >= 'A' && uc <= 'Z') {
            uc = static_cast<unsigned char>(uc + ('a' - 'A'));
        }
        if (ac != uc) {
            return false;
        }
    }
    return b[i] == '\0';
}

bool ShouldForwardBlazeHost(const char* name) noexcept {
    if (!name || name[0] == '\0') {
        return false;
    }
    size_t len = 0;
    while (len < 256u && name[len] != '\0') {
        ++len;
    }
    if (len == 0 || len >= 256u) {
        return false;
    }
    if (name[len - 1u] == '.') {
        --len;
        if (len == 0) {
            return false;
        }
    }

    // Exact Blaze / TurboRivals hostnames referenced by NFS14.exe.
    static constexpr const char* kBlazeHosts[] = {
        "gosredirector.ea.com",
        "gosredirector.online.ea.com",
        "gosredirector.scert.ea.com",
        "gosredirector.stest.ea.com",
        "demangler.ea.com",
        "gosca.ea.com",
        "peach.online.ea.com",
    };
    for (const char* host : kBlazeHosts) {
        if (AsciiEqualsIgnoreCase(name, len, host)) {
            return true;
        }
    }
    return false;
}

void FormatFirstHostentIpv4(const hostent* he, char* outBuf, size_t outCap) noexcept {
    if (!outBuf || outCap == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (!he || he->h_addrtype != AF_INET || he->h_length < 4 || !he->h_addr_list || !he->h_addr_list[0]) {
        std::snprintf(outBuf, outCap, "unknown");
        return;
    }
    const auto* b = reinterpret_cast<const uint8_t*>(he->h_addr_list[0]);
    std::snprintf(outBuf, outCap, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

hostent* WSAAPI Hooked_Gethostbyname(const char* name) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeDnsCalls);
    const FnGetHostByName orig = g_origGethostbyname.load(std::memory_order_acquire);
    if (!orig) {
        return nullptr;
    }
    if (g_configuredBlazeRedirector[0] != '\0' && ShouldForwardBlazeHost(name)) {
        hostent* res = orig(g_configuredBlazeRedirector);
        if (!res) {
            const DWORD wsaErr = GetLastError();
            log::Warn(
                "OnlineNetworkFix: BlazeRedirector failed to resolve override '%s' for '%s' (err=%lu).",
                g_configuredBlazeRedirector,
                name,
                wsaErr);
            SetLastError(wsaErr);
            return nullptr;
        }
        char resolvedIp[32]{};
        FormatFirstHostentIpv4(res, resolvedIp, sizeof(resolvedIp));
        if (!g_loggedDnsRedirectOnce.exchange(true, std::memory_order_acq_rel)) {
            log::Info(
                "OnlineNetworkFix: BlazeRedirector redirected '%s' -> '%s' (resolved %s) via WS2_32!gethostbyname.",
                name,
                g_configuredBlazeRedirector,
                resolvedIp);
        } else {
            log::Debug(
                "OnlineNetworkFix: BlazeRedirector redirected '%s' -> '%s' (resolved %s).",
                name,
                g_configuredBlazeRedirector,
                resolvedIp);
        }
        return res;
    }
    if (name && name[0] != '\0') {
        log::Debug("OnlineNetworkFix: BlazeRedirector passthrough '%s'.", name);
    }
    return orig(name);
}

bool InstallBlazeRedirectorIatHook(const char* redirectHost) {
    if (!redirectHost || redirectHost[0] == '\0') {
        return false;
    }
    if (g_origGethostbyname.load(std::memory_order_acquire) != nullptr) {
        return true;
    }

    // Verify NFS14.exe's WS2_32.dll!gethostbyname import thunk @ 0x140D0DEFC:
    //   FF 25 4E D1 69 00   jmp qword ptr [rip + 0x69D14E]  (-> 0x1413AB050)
    static constexpr uint8_t kExpectedThunkBytes[6] = {
        0xFF, 0x25, 0x4E, 0xD1, 0x69, 0x00,
    };
    if (!mem::IsMemoryReadable(kThunkGethostbyname, sizeof(kExpectedThunkBytes)) ||
        !mem::IsMemoryReadable(kIatSlotGethostbyname, sizeof(uintptr_t)) ||
        std::memcmp(
            reinterpret_cast<const void*>(kThunkGethostbyname),
            kExpectedThunkBytes,
            sizeof(kExpectedThunkBytes)) != 0) {
        log::Warn("OnlineNetworkFix: BlazeRedirector gethostbyname IAT/thunk signature mismatch; skipping redirector hook.");
        return false;
    }

    const auto curSlot = *reinterpret_cast<const FnGetHostByName*>(kIatSlotGethostbyname);
    if (!curSlot) {
        log::Warn("OnlineNetworkFix: BlazeRedirector gethostbyname IAT slot 0x1413AB050 is null; skipping redirector hook.");
        return false;
    }

    std::snprintf(g_configuredBlazeRedirector, sizeof(g_configuredBlazeRedirector), "%s", redirectHost);
    g_loggedDnsRedirectOnce.store(false, std::memory_order_release);
    g_origGethostbyname.store(curSlot, std::memory_order_release);

    void* orig = nullptr;
    if (!mem::PatchVtableSlot(
            kIatSlotGethostbyname,
            reinterpret_cast<void*>(&Hooked_Gethostbyname),
            &orig)) {
        g_origGethostbyname.store(nullptr, std::memory_order_release);
        g_configuredBlazeRedirector[0] = '\0';
        log::Error("OnlineNetworkFix: BlazeRedirector failed to patch WS2_32!gethostbyname IAT slot 0x1413AB050.");
        return false;
    }
    if (orig) {
        g_origGethostbyname.store(reinterpret_cast<FnGetHostByName>(orig), std::memory_order_release);
    }

    log::Info(
        "OnlineNetworkFix: BlazeRedirector override active -> '%s' (hooked WS2_32!gethostbyname IAT slot 0x%llX).",
        g_configuredBlazeRedirector,
        static_cast<unsigned long long>(kIatSlotGethostbyname));
    return true;
}

void __fastcall Hooked_ClientPresenceEntityEvent(void* self, const EntityEventView* ev) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activePresenceCalls);
    if (self != nullptr && ev != nullptr && ev->eventId == kEventIdBootSignIn && Config::Get().skipServerShutdownPopups) {
        if (g_redirectorProbeStarted.load(std::memory_order_acquire) &&
            !g_redirectorProbeCompleted.load(std::memory_order_acquire)) {
            const ULONGLONG deadline = GetTickCount64() + 150ULL;
            while (!g_redirectorProbeCompleted.load(std::memory_order_acquire) &&
                   GetTickCount64() < deadline) {
                Sleep(5);
            }
        }
        if (g_customRedirectorActive.load(std::memory_order_acquire)) {
            char ipBuf[64]{};
            AcquireSRWLockShared(&g_redirectorStateLock);
            std::snprintf(ipBuf, sizeof(ipBuf), "%s", g_customRedirectorIp);
            ReleaseSRWLockShared(&g_redirectorStateLock);
            log::Info(
                "OnlineNetworkFix: custom Blaze redirector detected for gosredirector.ea.com (%s); keeping boot sign-in active.",
                ipBuf[0] != '\0' ? ipBuf : "unknown");
        } else {
            auto getOnlineMgr = reinterpret_cast<FnGetOnlineManager>(kAddrGetOnlineManager);
            auto onSkipSignIn = reinterpret_cast<FnOnlineManagerOnSkipSignIn>(kAddrOnlineManagerOnSkipSignIn);
            auto fireEvent    = reinterpret_cast<FnEntityFireEvent>(kAddrEntityFireEvent);

            if (void* mgr = getOnlineMgr()) {
                onSkipSignIn(mgr);
            }

            // ClientPresenceEntity layout verified @ 0x14085CC4A..0x14085CC55:
            //   +0x20 = EntityBus* m_entityBus
            //   +0x28 = const PresenceEntityData* m_data
            const auto selfAddr = reinterpret_cast<uintptr_t>(self);
            void* entityBus     = *reinterpret_cast<void* const*>(selfAddr + 0x20ULL);
            const void* data    = *reinterpret_cast<const void* const*>(selfAddr + 0x28ULL);
            fireEvent(self, entityBus, data, kEventIdSignInSucceeded);

            if (g_staleLoopbackDetected.load(std::memory_order_acquire)) {
                char staleBuf[64]{};
                AcquireSRWLockShared(&g_redirectorStateLock);
                std::snprintf(staleBuf, sizeof(staleBuf), "%s", g_staleLoopbackIp);
                ReleaseSRWLockShared(&g_redirectorStateLock);
                log::Info(
                    "OnlineNetworkFix: gosredirector.ea.com resolves to %s but nothing is listening on TCP 42127 (stale hosts entry?); skipping dead Blaze sign-in.",
                    staleBuf[0] != '\0' ? staleBuf : "127.0.0.1");
            } else {
                log::Info("OnlineNetworkFix: skipped dead Blaze server sign-in (00090005 / shutdown popups bypassed -> Offline Singleplayer).");
            }
            return;
        }
    }

    if (const FnEntityEvent orig = g_origClientPresenceEvent.load(std::memory_order_acquire)) {
        orig(self, ev);
    }
}

} // namespace

void InstallOnlineNetworkFix() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    // Fix Blaze::QosManager::qosCallback bitwise OR typo (`or eax, 0x10` -> `test al, 0x10; nop`)
    // unconditionally so online / custom Blaze redirector sessions never query 'extn' on uncontacted probes.
    if (!g_blazeQosPatchApplied.load(std::memory_order_acquire) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrBlazeQosCallback,
            kAddrBlazeQosCallbackEnd,
            kSigBlazeQosCallback,
            sizeof(kSigBlazeQosCallback),
            "Blaze::QosManager::qosCallback",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrBlazeQosCheckContext,
            kExpectedBlazeQosCheckContext,
            sizeof(kExpectedBlazeQosCheckContext),
            "Blaze::QosManager::qosCallback CONTACTED check")) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrBlazeQosOrPatchSite,
                kExpectedBlazeQosOrBytes,
                kPatchedBlazeQosTestBytes,
                sizeof(kPatchedBlazeQosTestBytes),
                "Blaze::QosManager::qosCallback or->test")) {
            tx.Commit();
            g_blazeQosPatchApplied.store(true, std::memory_order_release);
            log::Info("OnlineNetworkFix: Patched Blaze::QosManager::qosCallback at 0x%llX (or eax, 0x10 -> test al, 0x10; nop).",
                      static_cast<unsigned long long>(kAddrBlazeQosOrPatchSite));
        }
    }

    // Bound Blaze::Xml2Decoder nesting depth (< 31) and DirtySDK::QosApiParseFirewallResponse
    // numinterfaces ([0..2]) unconditionally to block remote heap overflows on multiplayer servers.
    if (!*g_blazeXmlStartElementHook && !*g_qosFwNumIfHook &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrQosFwNumIfSite,
            kAddrQosFwChunkBegin,
            kAddrQosFwChunkEnd,
            "DirtySDK::QosApiParseFirewallResponse",
            true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeOnlineSecCalls, 200);
        if (tx.AddInlineVerified(
                g_blazeXmlStartElementHook,
                kAddrBlazeXmlStartElement,
                kAddrBlazeXmlStartElementEnd,
                kSigBlazeXmlStartElement,
                sizeof(kSigBlazeXmlStartElement),
                reinterpret_cast<void*>(&Hooked_BlazeXml2StartElement),
                "Blaze::Xml2Decoder::startElement",
                true) &&
            tx.AddMidVerified(
                g_qosFwNumIfHook,
                kAddrQosFwNumIfSite,
                kSigQosFwNumIfSite,
                sizeof(kSigQosFwNumIfSite),
                &OnQosApiFirewallNumInterfacesMid,
                "DirtySDK::QosApiParseFirewallResponse")) {
            tx.Commit();
            log::Info("OnlineNetworkFix: Armed Blaze::Xml2Decoder depth guard (<31) and DirtySDK::QosApi numinterfaces clamp (<=2).");
        } else {
            tx.Rollback();
            log::Warn("OnlineNetworkFix: Failed to arm Blaze/DirtySDK heap overflow guards; rolled back.");
        }
    }

    // Fix Blaze::HttpProtocolUtil::getContentTypeFromMimeType length typo (0x17 -> 0x11 for 17-byte "application/heat;").
    if (!g_blazeMimePatchApplied.load(std::memory_order_acquire) &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrBlazeMimeFnBegin,
            kAddrBlazeMimeFnEnd,
            kSigBlazeMimeFn,
            sizeof(kSigBlazeMimeFn),
            "Blaze::HttpProtocolUtil::getContentTypeFromMimeType",
            true) &&
        ru::hooks::VerifyPrologueBytes(
            kAddrBlazeMimeHeatCtx,
            kExpectedBlazeMimeHeatCtx,
            sizeof(kExpectedBlazeMimeHeatCtx),
            "Blaze::HttpProtocolUtil heat MIME check")) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrBlazeMimeHeatLen,
                kExpectedBlazeMimeLenByte,
                kPatchedBlazeMimeLenByte,
                sizeof(kPatchedBlazeMimeLenByte),
                "Blaze::HttpProtocolUtil 0x17->0x11")) {
            tx.Commit();
            g_blazeMimePatchApplied.store(true, std::memory_order_release);
            log::Info("OnlineNetworkFix: Patched Blaze::HttpProtocolUtil::getContentTypeFromMimeType (0x17 -> 0x11).");
        }
    }

    // Guard EA::XML::XmlReader against PI/DTD infinite loops, OOM memcpy NULL, and uninit mDecoderFn wild calls.
    if (!*g_xmlPiLoopEofHook &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlPiLoopEofSite, kAddrXmlPiBegin, kAddrXmlPiEnd, "XmlReader::ParsePI", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlDtdCloseSite, kAddrXmlDtdChunkBegin, kAddrXmlDtdChunkEnd, "XmlReader::ParseDoctype", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlCreateAllocSite, kAddrXmlCreateChunkBegin, kAddrXmlCreateChunkEnd, "XmlReader::CreateInputStream", true) &&
        ru::hooks::VerifyFunctionPdataContaining(kAddrXmlPushAfterCreate, kAddrXmlPushBegin, kAddrXmlPushEnd, "XmlReader::PushInputBuffer", true)) {
        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeOnlineSecCalls, 200);
        if (tx.AddMidVerified(g_xmlPiLoopEofHook, kAddrXmlPiLoopEofSite, kSigXmlPiLoopEof, sizeof(kSigXmlPiLoopEof), &OnXmlPiLoopEofMid, "XmlReader::ParsePI EOF") &&
            tx.AddMidVerified(g_xmlPiEqHook, kAddrXmlPiEqSite, kSigXmlPiEq, sizeof(kSigXmlPiEq), &OnXmlPiEqMid, "XmlReader::ParsePI '='") &&
            tx.AddMidVerified(g_xmlPiQuoteHook, kAddrXmlPiQuoteSite, kSigXmlPiQuote, sizeof(kSigXmlPiQuote), &OnXmlPiQuoteMid, "XmlReader::ParsePI quote") &&
            tx.AddMidVerified(g_xmlDtdCloseHook, kAddrXmlDtdCloseSite, kSigXmlDtdClose, sizeof(kSigXmlDtdClose), &OnXmlDtdCloseMid, "XmlReader::ParseDoctype ']'") &&
            tx.AddMidVerified(g_xmlCreateAllocHook, kAddrXmlCreateAllocSite, kSigXmlCreateAlloc, sizeof(kSigXmlCreateAlloc), &OnXmlCreateAllocMid, "XmlReader::CreateInputStream OOM") &&
            tx.AddMidVerified(g_xmlPushAfterCreateHook, kAddrXmlPushAfterCreate, kSigXmlPushAfterCreate, sizeof(kSigXmlPushAfterCreate), &OnXmlPushAfterCreateMid, "XmlReader::PushInputBuffer encoding")) {
            tx.Commit();
            log::Info("OnlineNetworkFix: Armed EA::XML::XmlReader PI/DTD hang guards and stream OOM/encoding safety hooks.");
        } else {
            tx.Rollback();
            log::Warn("OnlineNetworkFix: Failed to arm EA::XML::XmlReader safety hooks; rolled back.");
        }
    }

    // Fix EA::Json::JsonDomReader::CreateNode leak on non-node eventTypes (0x141058722 -> 0x141058905).
    if (!g_jsonCreateNodePatchApplied.load(std::memory_order_acquire) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrJsonCreateNodeLeak,
            kAddrJsonCreateNodeBegin,
            kAddrJsonCreateNodeEnd,
            "EA::Json::JsonDomReader::CreateNode",
            true)) {
        ru::hooks::HookTransaction tx;
        if (tx.AddBytePatchVerified(
                kAddrJsonCreateNodeLeak,
                kExpectedJsonCreateNodeLeak,
                kPatchedJsonCreateNodeJump,
                sizeof(kPatchedJsonCreateNodeJump),
                "EA::Json::JsonDomReader::CreateNode leak")) {
            tx.Commit();
            g_jsonCreateNodePatchApplied.store(true, std::memory_order_release);
            log::Info("OnlineNetworkFix: Patched EA::Json::JsonDomReader::CreateNode to return NULL before allocating on non-node events.");
        }
    }

    // Guard DIME event queue overflow leak + high-FPS reconnect timer, and fix OriginRichPresenceManager monotonic cooldown.
    if (!*g_dimeEnqueueHook && !*g_dimeDisconnHook && !*g_originRpCooldownHook &&
        ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDimeQueuePushBegin,
            kAddrDimeQueuePushEnd,
            kSigDimeEnqueue,
            sizeof(kSigDimeEnqueue),
            "DIME::DimeEventQueue::push",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrOriginRpCooldownSite,
            kAddrOriginRpUpdateBegin,
            kAddrOriginRpUpdateEnd,
            "OriginRichPresenceManager::update",
            true)) {
        g_dimeLastReconnectPollMs.store(0ULL, std::memory_order_relaxed);
        g_originRpCooldownEndMs.store(0ULL, std::memory_order_relaxed);
        g_originRpCooldownActive.store(false, std::memory_order_relaxed);

        ru::hooks::HookTransaction tx;
        tx.SetDrainCounter(&g_activeOnlineSecCalls, 200);
        if (tx.AddInlineVerified(
                g_dimeEnqueueHook,
                kAddrDimeEnqueueBegin,
                kAddrDimeEnqueueEnd,
                kSigDimeEnqueue,
                sizeof(kSigDimeEnqueue),
                reinterpret_cast<void*>(&Hooked_DimeEnqueueEvent),
                "DIME::DimeManager::enqueueEvent",
                true) &&
            tx.AddInlineVerified(
                g_dimeDisconnHook,
                kAddrDimeDisconnBegin,
                kAddrDimeDisconnEnd,
                kSigDimeDisconn,
                sizeof(kSigDimeDisconn),
                reinterpret_cast<void*>(&Hooked_DimeDisconnectedHandleEvent),
                "DIME::DimeDisconnectedState::handleEvent",
                true) &&
            tx.AddMidVerified(
                g_originRpCooldownHook,
                kAddrOriginRpCooldownSite,
                kSigOriginRpCooldown,
                sizeof(kSigOriginRpCooldown),
                &OnOriginRichPresenceCooldownMid,
                "OriginRichPresenceManager::update cooldown")) {
            tx.Commit();
            log::Info("OnlineNetworkFix: Armed DIME queue leak/reconnect-timer fixes and OriginRichPresence monotonic 60s throttle.");
        } else {
            tx.Rollback();
            log::Warn("OnlineNetworkFix: Failed to arm DIME/OriginRichPresence hooks; rolled back.");
        }
    }

    const Config cfg = Config::Get();
    const bool redirectorActive =
        (cfg.blazeRedirector[0] != '\0') && InstallBlazeRedirectorIatHook(cfg.blazeRedirector);
    if (cfg.blazeRedirector[0] == '\0') {
        log::Debug("OnlineNetworkFix: BlazeRedirector not configured in INI; using system DNS / hosts.");
    }

    if (!cfg.skipServerShutdownPopups) {
        log::Info("OnlineNetworkFix: SkipServerShutdownPopups=0; keeping stock Blaze startup sign-in flow.");
        return;
    }
    if (redirectorActive) {
        log::Info(
            "OnlineNetworkFix: BlazeRedirector='%s' configured in INI; keeping stock Blaze startup sign-in flow.",
            cfg.blazeRedirector);
        return;
    }
    if (g_origClientPresenceEvent.load(std::memory_order_acquire) != nullptr) {
        return;
    }

    // Native SkipSignIn block inside ClientPresenceEntity::event @ 0x14085CC2A..0x14085CC5A (48 bytes):
    //   41 81 F8 10 8B 8A 01 | 0F 85 A3 03 00 00 | E8 F4 5E FE FF | 48 8B C8 | E8 6C 7A FF FF |
    //   41 B9 52 34 B3 A9    | 4C 8B 46 28       | 48 8B 56 20    | 48 8B CE | E8 F6 38 9E FF
    static constexpr uint8_t kExpectedSkipBlockBytes[48] = {
        0x41, 0x81, 0xF8, 0x10, 0x8B, 0x8A, 0x01,
        0x0F, 0x85, 0xA3, 0x03, 0x00, 0x00,
        0xE8, 0xF4, 0x5E, 0xFE, 0xFF,
        0x48, 0x8B, 0xC8,
        0xE8, 0x6C, 0x7A, 0xFF, 0xFF,
        0x41, 0xB9, 0x52, 0x34, 0xB3, 0xA9,
        0x4C, 0x8B, 0x46, 0x28,
        0x48, 0x8B, 0x56, 0x20,
        0x48, 0x8B, 0xCE,
        0xE8, 0xF6, 0x38, 0x9E, 0xFF,
    };

    if (!mem::IsMemoryReadable(kVtableClientPresence, 0x30) ||
        !mem::IsMemoryReadable(kAddrClientPresenceSkipBlock, sizeof(kExpectedSkipBlockBytes))) {
        log::Warn("OnlineNetworkFix: ClientPresenceEntity vtable or SkipSignIn code page is not readable; skipping hook.");
        return;
    }

    const uintptr_t curSlot0 = *reinterpret_cast<const uintptr_t*>(kVtableClientPresence);
    const uintptr_t curSlot5 = *reinterpret_cast<const uintptr_t*>(kVtableSlotClientPresenceEvent);
    if (curSlot0 != kExpectedClientPresenceGetType || curSlot5 != kExpectedClientPresenceEvent) {
        log::Warn(
            "OnlineNetworkFix: ClientPresenceEntity vtable mismatch (slot[0]=0x%llX, slot[5]=0x%llX); skipping hook.",
            static_cast<unsigned long long>(curSlot0),
            static_cast<unsigned long long>(curSlot5));
        return;
    }

    if (std::memcmp(
            reinterpret_cast<const void*>(kAddrClientPresenceSkipBlock),
            kExpectedSkipBlockBytes,
            sizeof(kExpectedSkipBlockBytes)) != 0) {
        log::Warn(
            "OnlineNetworkFix: native SkipSignIn signature mismatch at 0x%llX; skipping hook.",
            static_cast<unsigned long long>(kAddrClientPresenceSkipBlock));
        return;
    }

    g_customRedirectorActive.store(false, std::memory_order_release);
    g_staleLoopbackDetected.store(false, std::memory_order_release);
    g_redirectorProbeStarted.store(false, std::memory_order_release);
    g_redirectorProbeCompleted.store(false, std::memory_order_release);
    AcquireSRWLockExclusive(&g_redirectorStateLock);
    g_customRedirectorIp[0] = '\0';
    g_staleLoopbackIp[0]    = '\0';
    ReleaseSRWLockExclusive(&g_redirectorStateLock);

    g_origClientPresenceEvent.store(
        *reinterpret_cast<const FnEntityEvent*>(kVtableSlotClientPresenceEvent),
        std::memory_order_release);
    void* orig = nullptr;
    if (mem::PatchVtableSlot(
            kVtableSlotClientPresenceEvent,
            reinterpret_cast<void*>(&Hooked_ClientPresenceEntityEvent),
            &orig)) {
        if (orig) {
            g_origClientPresenceEvent.store(reinterpret_cast<FnEntityEvent>(orig), std::memory_order_release);
        }

        // Launch non-blocking redirector detection on the Windows threadpool (outside DllMain /
        // LdrpLoaderLock) so custom Blaze redirectors (local or remote) keep boot sign-in active.
        if (auto* ctx = new (std::nothrow) RedirectorProbeContext{}) {
            if (PTP_WORK work = CreateThreadpoolWork(&DetectCustomRedirectorWorkCallback, ctx, nullptr)) {
                g_redirectorProbeCtx.store(ctx, std::memory_order_release);
                g_redirectorProbeWork.store(work, std::memory_order_release);
                g_redirectorProbeStarted.store(true, std::memory_order_release);
                SubmitThreadpoolWork(work);
            } else {
                delete ctx;
                log::Warn("OnlineNetworkFix: CreateThreadpoolWork failed (err=%lu); defaulting to Blaze skip.", GetLastError());
            }
        }

        log::Info(
            "OnlineNetworkFix: installed ClientPresenceEntity::event startup popup bypass at vtable slot 0x%llX.",
            static_cast<unsigned long long>(kVtableSlotClientPresenceEvent));
    } else {
        g_origClientPresenceEvent.store(nullptr, std::memory_order_release);
        log::Error(
            "OnlineNetworkFix: failed to patch ClientPresenceEntity vtable slot 0x%llX.",
            static_cast<unsigned long long>(kVtableSlotClientPresenceEvent));
    }
}

} // namespace ru::gameplay
