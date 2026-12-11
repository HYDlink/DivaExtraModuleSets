#include "native_hooks.h"
#include "native_layout.h"
#include "utf8_util.h"
#include <detours.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

namespace diva {
using namespace native;

namespace {
using InputFn=void*(__fastcall*)(int);
using GetSaveDataFn=uintptr_t(__fastcall*)();
using GetSlotConfigFn=void*(__fastcall*)(uintptr_t,int32_t,uint32_t);
using GetSlotConfigConstFn=void*(__fastcall*)(uintptr_t,int32_t,int32_t);
using GetSoundConfigFn=void*(__fastcall*)(uintptr_t,int32_t,char);
using LoadSaveDataFn=void(__fastcall*)(uintptr_t);
using SaveSaveDataFn=void(__fastcall*)(uintptr_t);
using CycleCustomizeScopeFn=uint8_t(__fastcall*)();
using ApplySongOutfitFn=void(__fastcall*)(uintptr_t,int32_t,uintptr_t);
using CustomizeCtrlFn=uint8_t(__fastcall*)(uintptr_t);
using SceneChangeScopeFn=void(__fastcall*)(uintptr_t);
using PvSelSwitchCtrlFn=uint8_t(__fastcall*)(uintptr_t);
using PvSelPs4CtrlFn=uint8_t(__fastcall*)(uintptr_t);
using PvSelPs4DestFn=uint8_t(__fastcall*)(uintptr_t);
using IsPs4BoolFn=uint8_t(__fastcall*)();
using PvSelPs4RefreshScopeUiFn=void(__fastcall*)(uintptr_t,uint64_t,uintptr_t,uint8_t);
using PvSelSetScopeUiFn=void(__fastcall*)(uintptr_t,int32_t);
using PvSelApplyOutfitFn=void(__fastcall*)(uintptr_t,int32_t);
using PvSelGetPanelFn=uintptr_t(__fastcall*)(uintptr_t);
using PvSelSetPanelPvFn=void(__fastcall*)(uintptr_t,int32_t);
using IsPlaylistModeFn=uint8_t(__fastcall*)();
using GetLanguageDirFn=const char*(__fastcall*)();
using GetDefaultModuleIdFn=int32_t(__fastcall*)(int32_t);
using GetModuleTableFn=uintptr_t(__fastcall*)();
using GetCustomizeItemTableFn=uintptr_t(__fastcall*)();
using GetPvDbFn=uintptr_t(__fastcall*)();
using GetPvEntryFn=uintptr_t(__fastcall*)(uintptr_t,int32_t);
using GetPerformerCountFn=uint64_t(__fastcall*)(uintptr_t);
using GetPerformerCharaFn=int32_t(__fastcall*)(uintptr_t,int32_t);
using GetPerformerCostumeFn=int32_t(__fastcall*)(uintptr_t,int32_t);

extern "C" {
void* __fastcall ThunkGetSlotConfig(uintptr_t save,int32_t pvId,uint32_t slot);
void* __fastcall ThunkGetSlotConfigConst(uintptr_t save,int32_t pvId,int32_t slot);
void* __fastcall ThunkGetSoundConfig(uintptr_t save,int32_t pvId,char useGlobalDefault);
uint8_t __fastcall ThunkCycleCustomizeScope();
void __fastcall ThunkApplySongOutfit(uintptr_t work,int32_t pvId,uintptr_t overrideTable);
void __fastcall ThunkPvSelSetScopeUi(uintptr_t panel,int32_t scope);

void* __fastcall HookGetSlotConfigImpl(uintptr_t save,int32_t pvId,uint32_t slot);
void* __fastcall HookGetSlotConfigConstImpl(uintptr_t save,int32_t pvId,int32_t slot);
void* __fastcall HookGetSoundConfigImpl(uintptr_t save,int32_t pvId,char useGlobalDefault);
uint8_t __fastcall HookCycleCustomizeScopeImpl();
void __fastcall HookApplySongOutfitImpl(uintptr_t work,int32_t pvId,uintptr_t overrideTable);
void __fastcall HookPvSelSetScopeUiImpl(uintptr_t panel,int32_t scope);
}

InputFn originalInput=nullptr;
GetSlotConfigFn originalGetSlotConfig=nullptr;
GetSlotConfigConstFn originalGetSlotConfigConst=nullptr;
GetSoundConfigFn originalGetSoundConfig=nullptr;
LoadSaveDataFn originalLoadSaveData=nullptr;
SaveSaveDataFn originalSaveSaveData=nullptr;
CycleCustomizeScopeFn originalCycleScope=nullptr;
ApplySongOutfitFn originalApplySongOutfit=nullptr;
CustomizeCtrlFn originalCustomizeCtrl=nullptr;
PvSelSwitchCtrlFn originalPvSelCtrl=nullptr;
PvSelPs4CtrlFn originalPvSelPs4Ctrl=nullptr;
PvSelPs4DestFn originalPvSelPs4Dest=nullptr;
PvSelSetScopeUiFn originalPvSelSetScopeUi=nullptr;

struct BridgeState {
    uintptr_t base=0;
    bool isGameHost=false;
    bool supported=false;
    bool inputReady=false;
    std::string diagnostic;

    std::mutex configMutex;
    ModSettings settings{};
    ActiveSlot activeSlot{SlotKind::Shared,0};
    int32_t expectedNativeScope=0;
    uint64_t slotGeneration=1;
    uint64_t lastUiSlotGeneration=0;
    std::optional<ActiveSlot> pendingJumpSlot;
    std::optional<ActiveSlot> pendingCustomizeJump;
    bool pendingDisableAfterCustomizeJump=false;
    bool executingCustomizeJump=false;
    bool pendingSongSelectRefresh=false;

    SlotStore store;
    bool saveLoaded=false;
    bool loadedFromDisk=false;
    fs::path saveFilePath;
    bool hasPendingSaveResult=false;
    bool lastSaveOk=true;

    std::mutex workerMutex;
    std::condition_variable workerCv;
    bool workerStop=false;
    uint64_t dirtyEpoch=0;
    std::thread saveWorker;

    std::array<ModuleEquip,CustomizeSet::kPerformerSlots> sharedFallbackModules{};
    std::array<ModuleEquip,CustomizeSet::kPerformerSlots> songFallbackModules{};
    std::map<int32_t,SlotStore::DefaultModules> songDefaultsCache;
    bool needSongDefaultsWarmup=false;
    std::array<uint8_t,CustomizeSet::kSoundBytes> fallbackSound{};

    std::atomic<uintptr_t> activePvSelPs4{0};
    std::atomic<uint64_t> activePvSelPs4Tick{0};
    bool ps4HooksAttached=false;
    std::mutex ftDiagMutex;
    std::string lastFtSongDiag;
    std::string lastFtCustDiag;

    std::mutex nameCacheMutex;
    std::unordered_map<int32_t,std::string> moduleNameCache;
    std::unordered_map<int32_t,std::string> itemNameCache;
};

BridgeState& State() {
    static BridgeState* s=new BridgeState;
    return *s;
}

void EmitLog(const std::string& message) {
    if(Bridge().logCallback) Bridge().logCallback(message);
}

bool IsDemoModeActive() {
    uint8_t flag=0;
    return State().base && ReadAt(State().base+rva::kSpecialDemoModeFlag,flag) && flag!=0;
}

bool IsFutureToneMode() {
    uint8_t flag=0;
    return State().base && ReadAt(State().base+rva::kFutureToneMode,flag) && flag!=0;
}

bool CallIsPlaylistMode() {
    const auto base=State().base;
    if(!base || !IsExecutable(base+rva::kIsPlaylistMode)) return false;
    __try {
        return reinterpret_cast<IsPlaylistModeFn>(base+rva::kIsPlaylistMode)()!=0;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallIsPs4PlaylistMode() {
    const auto base=State().base;
    if(!base || !IsExecutable(base+rva::kPvSelPs4IsPlaylist)) return false;
    __try {
        return reinterpret_cast<IsPs4BoolFn>(base+rva::kPvSelPs4IsPlaylist)()!=0;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallIsPs4SurvivalMode() {
    const auto base=State().base;
    if(!base || !IsExecutable(base+rva::kPvSelPs4IsSurvival)) return false;
    __try {
        return reinterpret_cast<IsPs4BoolFn>(base+rva::kPvSelPs4IsSurvival)()!=0;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallIsAnyPlaylistMode() {
    return CallIsPlaylistMode() || (IsFutureToneMode() && CallIsPs4PlaylistMode());
}

uintptr_t ActivePvSelPs4() {
    auto& st=State();
    const uintptr_t ptr=st.activePvSelPs4.load(std::memory_order_acquire);
    if(!ptr) return 0;
    const uint64_t tick=st.activePvSelPs4Tick.load(std::memory_order_acquire);
    const uint64_t now=GetTickCount64();
    if(now<tick || (now-tick)>250u) return 0;
    return ptr;
}

int32_t ResolvePvSelPs4PvId(uintptr_t ps4Sel,int32_t* outRawPv=nullptr,int32_t* outAltPv=nullptr) {
    if(!ps4Sel) return 0;
    int32_t rawPv=0,altPv=0;
    ReadAt(ps4Sel+pv_sel_ps4::kPvId,rawPv);
    ReadAt(ps4Sel+pv_sel_ps4::kAltPvId,altPv);
    if(outRawPv) *outRawPv=rawPv;
    if(outAltPv) *outAltPv=altPv;
    int32_t pv=rawPv;
    if(pv==pv_sel_ps4::kRandomPvId) {
        uintptr_t data2=0,entry=0;
        int32_t randId=0;
        if(ReadAt(ps4Sel+pv_sel_ps4::kRandomPv,data2) && data2
            && ReadAt(data2,entry) && entry && ReadAt(entry,randId) && randId>0 && randId<10000000) {
            pv=randId;
        } else if(altPv>0 && altPv<10000000) {
            pv=altPv;
        }
    }
    return (pv>0 && pv<10000000)?pv:0;
}

uintptr_t CallGetSaveData() {
    const auto base=State().base;
    if(!base || !IsExecutable(base+rva::kGetSaveData)) return 0;
    __try {
        return reinterpret_cast<GetSaveDataFn>(base+rva::kGetSaveData)();
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

std::string ReadGameSaveDirectory() {
    const auto base=State().base;
    if(!base) return {};
    const uintptr_t strAddr=base+rva::kSaveDirString;
    uint64_t len=0,cap=0;
    if(!ReadAt(strAddr+16,len) || !ReadAt(strAddr+24,cap) || len==0 || len>=512 || cap<len) return {};
    uintptr_t bufAddr=strAddr;
    if(cap>=16) {
        if(!ReadAt(strAddr,bufAddr) || !bufAddr) return {};
    }
    std::string dir(static_cast<size_t>(len),'\0');
    SIZE_T got=0;
    if(!ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(bufAddr),dir.data(),static_cast<SIZE_T>(len),&got) || got!=len) return {};
    while(!dir.empty() && dir.back()=='\0') dir.pop_back();
    return dir;
}

fs::path ResolveSaveFilePath() {
    if(!State().saveFilePath.empty()) return State().saveFilePath;
    std::string dir=ReadGameSaveDirectory();
    if(!dir.empty()) {
        fs::path p=fs::path(Wide(dir))/SlotStore::kDefaultFileName;
        State().saveFilePath=p;
        return p;
    }
    // 备选回退：仅当 %APPDATA%\SEGA\Project DIVA MEGA39's\Steam 下存在唯一账户目录时使用。
    wchar_t* appdata=nullptr;
    size_t appdataLen=0;
    if(_wdupenv_s(&appdata,&appdataLen,L"APPDATA")==0 && appdata) {
        const fs::path steamRoot=fs::path(appdata)/L"SEGA"/L"Project DIVA MEGA39's"/L"Steam";
        free(appdata);
        std::error_code ec;
        if(fs::exists(steamRoot,ec)) {
            std::vector<fs::path> dirs;
            for(const auto& entry:fs::directory_iterator(steamRoot,ec)) {
                if(entry.is_directory(ec)) dirs.push_back(entry.path());
            }
            if(dirs.size()==1) {
                State().saveFilePath=dirs.front()/SlotStore::kDefaultFileName;
                return State().saveFilePath;
            }
        }
    }
    return {};
}

void SeedDefaultSoundFromSave(uintptr_t save) {
    if(!save) return;
    std::array<uint8_t,CustomizeSet::kSoundBytes> sound{};
    SIZE_T got=0;
    if(ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(save+save_offsets::kDefaultSound),sound.data(),sound.size(),&got) && got==sound.size()) {
        if(SlotStore::IsCorruptedSoundBlock(sound.data())) {
            EmitLog("警告：检测到默认按键音模板异常，已忽略该次模板采样以避免污染扩展槽位。");
            return;
        }
        State().store.SetDefaultSoundTemplate(sound.data());
        std::memcpy(State().fallbackSound.data(),sound.data(),sound.size());
    }
}

void ScheduleBackgroundSave();

void EnsureLoadedLocked(uintptr_t save) {
    if(State().saveLoaded) return;
    const fs::path filePath=ResolveSaveFilePath();
    if(filePath.empty()) return;
    if(save) SeedDefaultSoundFromSave(save);
    const bool loaded=State().store.LoadFromFile(filePath);
    State().saveLoaded=true;
    State().loadedFromDisk=loaded;
    if(loaded) {
        State().needSongDefaultsWarmup=true;
        State().activeSlot=ClampActiveSlot(State().store.GetActiveSlot(),State().settings.sharedSlots,State().settings.songSlots);
        State().store.SetActiveSlot(State().activeSlot);
        if(State().settings.enabled && save) {
            State().expectedNativeScope=NativeScopeFor(State().activeSlot);
            WriteAt(save+save_offsets::kScope,State().expectedNativeScope);
            ++State().slotGeneration;
        }
        if(State().store.IsDirty()) {
            EmitLog("已自动修复扩展存档中异常的旧版按键音数据（服装搭配已完整保留），将后台写回。");
            ScheduleBackgroundSave();
        }
        EmitLog("已从云存档文件读取扩展槽位："+Utf8(filePath.wstring()));
    } else {
        EmitLog("未找到既有扩展存档，将在首次修改或游戏存档时创建："+Utf8(filePath.wstring()));
    }
}

// 必须在未持有 configMutex 时调用，禁止持锁调用游戏原生 PV/模型数据库函数。
std::optional<SlotStore::DefaultModules> ResolveSongDefaultModulesNative(int32_t pvId) {
    const auto& st=State();
    if(!st.supported || !st.base || pvId<=0) return std::nullopt;
    const uintptr_t base=st.base;
    for(const uintptr_t rvaAddr:{rva::kGetPvDb,rva::kGetPvEntry,rva::kGetPerformerCount,
                                 rva::kGetPerformerChara,rva::kGetPerformerCostume,
                                 rva::kGetModuleTable,rva::kGetDefaultModuleId}) {
        if(!IsExecutable(base+rvaAddr)) return std::nullopt;
    }
    __try {
        const uintptr_t pvDb=reinterpret_cast<GetPvDbFn>(base+rva::kGetPvDb)();
        if(!pvDb) return std::nullopt;
        const uintptr_t entry=reinterpret_cast<GetPvEntryFn>(base+rva::kGetPvEntry)(pvDb,pvId);
        if(!entry) return std::nullopt;
        const uint64_t count=std::min<uint64_t>(
            reinterpret_cast<GetPerformerCountFn>(base+rva::kGetPerformerCount)(entry),
            CustomizeSet::kPerformerSlots);
        const uintptr_t moduleTable=reinterpret_cast<GetModuleTableFn>(base+rva::kGetModuleTable)();
        uintptr_t modBegin=0,modEnd=0;
        if(moduleTable) {
            modBegin=*reinterpret_cast<const uintptr_t*>(moduleTable);
            modEnd=*reinterpret_cast<const uintptr_t*>(moduleTable+8);
            if(!modBegin || modEnd<=modBegin || (modEnd-modBegin)%0xC0u!=0 || (modEnd-modBegin)/0xC0u>65536u) {
                modBegin=modEnd=0;
            }
        }
        // PvEntry +0x98/+0xA0 为演出角色记录向量（PC 1.03 步长 0x44）：
        // +0x08 为 costume，+0x0C 为 pv_costume[0]（零基；Mod 追加角色如 GUMI 的 pv_costume 可大于 0x1F2）。
        const uintptr_t perfBegin=*reinterpret_cast<const uintptr_t*>(entry+0x98);
        const uintptr_t perfEnd=*reinterpret_cast<const uintptr_t*>(entry+0xA0);
        const bool perfVecValid=perfBegin && perfEnd>perfBegin && (perfEnd-perfBegin)%0x44u==0;

        auto findModuleByCharaAndCos=[&](int32_t chara,int32_t cos) -> int32_t {
            if(cos<0 || modBegin>=modEnd) return -1;
            for(uintptr_t cur=modBegin;cur<modEnd;cur+=0xC0u) {
                if(*reinterpret_cast<const int32_t*>(cur+0x08)==chara
                    && *reinterpret_cast<const int32_t*>(cur+0x0C)==cos) {
                    return *reinterpret_cast<const int32_t*>(cur);
                }
            }
            return -1;
        };

        SlotStore::DefaultModules defaults{};
        for(size_t i=0;i<count;++i) {
            const int32_t chara=reinterpret_cast<GetPerformerCharaFn>(base+rva::kGetPerformerChara)(entry,static_cast<int32_t>(i));
            int32_t modId=-1;
            // 1. 优先使用曲目推荐/默认服装 pv_costume[0]（支持 Mod 追加角色与大于 0x1F2 的扩展 COS 编号）。
            if(perfVecValid && (perfBegin+i*0x44u+0x10u)<=perfEnd) {
                const int32_t pvCos=*reinterpret_cast<const int32_t*>(perfBegin+i*0x44u+0x0C);
                if(pvCos>=0) modId=findModuleByCharaAndCos(chara,pvCos);
            }
            // 2. 其次尝试原生 performer costume (+0x08)。
            if(modId<0) {
                const int32_t cos=reinterpret_cast<GetPerformerCostumeFn>(base+rva::kGetPerformerCostume)(entry,static_cast<int32_t>(i));
                if(cos>=0) modId=findModuleByCharaAndCos(chara,cos);
            }
            // 3. 最后回退角色默认服装。
            if(modId<0) {
                modId=reinterpret_cast<GetDefaultModuleIdFn>(base+rva::kGetDefaultModuleId)(chara);
            }
            defaults[i]=modId>=0?modId:0;
        }
        return defaults;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return std::nullopt;
    }
}

// 必须在未持有 configMutex 时调用。
SlotStore::DefaultModules EnsureSongDefaultsResolved(int32_t pvId) {
    SlotStore::DefaultModules fallback{};
    if(pvId<=0) return fallback;
    auto& st=State();
    {
        std::lock_guard lock(st.configMutex);
        const auto it=st.songDefaultsCache.find(pvId);
        if(it!=st.songDefaultsCache.end()) return it->second;
    }
    const auto resolved=ResolveSongDefaultModulesNative(pvId);
    if(!resolved.has_value()) return fallback;
    {
        std::lock_guard lock(st.configMutex);
        st.songDefaultsCache[pvId]=*resolved;
        st.store.SetSongDefaultModules(pvId,*resolved);
    }
    return *resolved;
}

// 必须在未持有 configMutex 时调用。
void WarmupStoredSongDefaults() {
    auto& st=State();
    std::vector<int32_t> pvIds;
    {
        std::lock_guard lock(st.configMutex);
        if(!st.needSongDefaultsWarmup) return;
        st.needSongDefaultsWarmup=false;
        pvIds=st.store.ListStoredSongPvIds();
    }
    for(const int32_t pvId:pvIds) {
        EnsureSongDefaultsResolved(pvId);
    }
}

void ScheduleBackgroundSave() {
    auto& st=State();
    {
        std::lock_guard lock(st.workerMutex);
        ++st.dirtyEpoch;
    }
    st.workerCv.notify_one();
}

void SyncSaveScopeAndNotify(uintptr_t save,ActiveSlot nextSlot) {
    auto& st=State();
    st.activeSlot=nextSlot;
    st.expectedNativeScope=NativeScopeFor(nextSlot);
    if(save) WriteAt(save+save_offsets::kScope,st.expectedNativeScope);
    ++st.slotGeneration;
    st.store.SetActiveSlot(nextSlot);
    ScheduleBackgroundSave();
}

void SaveWorkerProc() {
    auto& st=State();
    std::unique_lock lock(st.workerMutex);
    uint64_t savedEpoch=0;
    while(!st.workerStop) {
        st.workerCv.wait(lock,[&]{ return st.workerStop || st.dirtyEpoch!=savedEpoch; });
        if(st.workerStop) break;
        const uint64_t targetEpoch=st.dirtyEpoch;
        // 1.2s 防抖：连续按 F4 切槽时合并为一次原子写盘。
        st.workerCv.wait_for(lock,std::chrono::milliseconds(1200),[&]{ return st.workerStop; });
        if(st.workerStop) break;
        if(st.dirtyEpoch!=targetEpoch) continue;
        savedEpoch=targetEpoch;
        lock.unlock();
        fs::path path;
        bool shouldWrite=false;
        {
            std::lock_guard cfgLock(st.configMutex);
            path=ResolveSaveFilePath();
            shouldWrite=!path.empty() && st.saveLoaded && st.store.IsDirty();
        }
        if(shouldWrite) {
            const bool ok=st.store.SaveAtomic(path);
            std::lock_guard cfgLock(st.configMutex);
            st.hasPendingSaveResult=true;
            st.lastSaveOk=ok;
            if(!ok) EmitLog("后台原子写入扩展存档失败："+Utf8(path.wstring()));
        }
        lock.lock();
    }
}

void* __fastcall HookInput(int player) {
    if(Bridge().captures.load(std::memory_order_relaxed)) return originalInput(1);
    return originalInput(player);
}
} // 暂闭匿名命名空间以导出 extern "C" 实现函数给 MASM 跳板调用。

extern "C" void* __fastcall HookGetSlotConfigImpl(uintptr_t save,int32_t pvId,uint32_t slot) {
    if(!save || IsDemoModeActive()) return originalGetSlotConfig(save,pvId,slot);
    void* customResult=nullptr;
    auto& st=State();
    for(int pass=0;pass<2;++pass) {
        bool needWarmup=false;
        bool needSongDefaults=false;
        {
            std::lock_guard lock(st.configMutex);
            const ActiveSlot active=st.activeSlot;
            if(!(st.settings.enabled && slot<CustomizeSet::kPerformerSlots && active.IsExtended()
                && pvId!=700 && pvId!=701 && (active.kind==SlotKind::Shared || pvId>0))) {
                break;
            }
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
            const SlotStore::DefaultModules* cachedDefaults=nullptr;
            if(active.kind==SlotKind::Song) {
                const auto it=st.songDefaultsCache.find(pvId);
                if(it!=st.songDefaultsCache.end()) {
                    cachedDefaults=&it->second;
                } else if(pass==0) {
                    needSongDefaults=true;
                }
            }
            if(!needWarmup && !needSongDefaults) {
                ModuleEquip* equip=(active.kind==SlotKind::Shared)
                    ? st.store.GetOrCreateSharedModule(static_cast<uint32_t>(active.index),slot)
                    : st.store.GetOrCreateSongModule(pvId,static_cast<uint32_t>(active.index),slot);
                if(equip && equip->moduleId<0) {
                    equip->moduleId=(cachedDefaults && (*cachedDefaults)[slot]>=0)?(*cachedDefaults)[slot]:0;
                }
                customResult=equip;
                ScheduleBackgroundSave();
                break;
            }
        }
        if(needWarmup) WarmupStoredSongDefaults();
        if(needSongDefaults) EnsureSongDefaultsResolved(pvId);
    }
    if(customResult) return customResult;
    return originalGetSlotConfig(save,pvId,slot);
}

extern "C" void* __fastcall HookGetSlotConfigConstImpl(uintptr_t save,int32_t pvId,int32_t slot) {
    if(!save || IsDemoModeActive()) return originalGetSlotConfigConst(save,pvId,slot);
    void* customResult=nullptr;
    auto& st=State();
    for(int pass=0;pass<2;++pass) {
        bool needWarmup=false;
        bool needSongDefaults=false;
        {
            std::lock_guard lock(st.configMutex);
            const ActiveSlot active=st.activeSlot;
            if(!(st.settings.enabled && slot>=0 && slot<static_cast<int32_t>(CustomizeSet::kPerformerSlots)
                && active.IsExtended() && pvId!=700 && pvId!=701 && (active.kind==SlotKind::Shared || pvId>0))) {
                break;
            }
            const uint32_t performer=static_cast<uint32_t>(slot);
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
            const SlotStore::DefaultModules* cachedDefaults=nullptr;
            if(active.kind==SlotKind::Song) {
                const auto it=st.songDefaultsCache.find(pvId);
                if(it!=st.songDefaultsCache.end()) {
                    cachedDefaults=&it->second;
                } else if(pass==0) {
                    needSongDefaults=true;
                }
            }
            if(!needWarmup && !needSongDefaults) {
                if(active.kind==SlotKind::Shared) {
                    if(const ModuleEquip* existing=st.store.FindSharedModule(static_cast<uint32_t>(active.index),performer)) {
                        if(existing->moduleId>=0) {
                            customResult=const_cast<ModuleEquip*>(existing);
                        } else {
                            st.sharedFallbackModules[performer]=*existing;
                            st.sharedFallbackModules[performer].moduleId=0;
                            customResult=&st.sharedFallbackModules[performer];
                        }
                    } else {
                        st.sharedFallbackModules[performer]=ModuleEquip{};
                        customResult=&st.sharedFallbackModules[performer];
                    }
                } else {
                    const int32_t defMod=(cachedDefaults && (*cachedDefaults)[performer]>=0)?(*cachedDefaults)[performer]:0;
                    // 只读查询绝不插入空白歌曲记录，防止浏览曲库时膨胀 .dat。
                    if(const ModuleEquip* existing=st.store.FindSongModule(pvId,static_cast<uint32_t>(active.index),performer)) {
                        if(existing->moduleId>=0) {
                            customResult=const_cast<ModuleEquip*>(existing);
                        } else {
                            st.songFallbackModules[performer]=*existing;
                            st.songFallbackModules[performer].moduleId=defMod;
                            customResult=&st.songFallbackModules[performer];
                        }
                    } else {
                        st.songFallbackModules[performer]=ModuleEquip{defMod,{-1,-1,-1,-1,-1},0x1Fu};
                        customResult=&st.songFallbackModules[performer];
                    }
                }
                break;
            }
        }
        if(needWarmup) WarmupStoredSongDefaults();
        if(needSongDefaults) EnsureSongDefaultsResolved(pvId);
    }
    if(customResult) return customResult;
    return originalGetSlotConfigConst(save,pvId,slot);
}

extern "C" void* __fastcall HookGetSoundConfigImpl(uintptr_t save,int32_t pvId,char useGlobalDefault) {
    if(!save || useGlobalDefault!='\0' || pvId==700 || pvId==701 || IsDemoModeActive()) {
        return originalGetSoundConfig(save,pvId,useGlobalDefault);
    }
    void* customResult=nullptr;
    bool needWarmup=false;
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        const ActiveSlot active=st.activeSlot;
        if(st.settings.enabled && active.IsExtended() && (active.kind==SlotKind::Shared || pvId>0)) {
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
            uint8_t* soundPtr=(active.kind==SlotKind::Shared)
                ? st.store.GetOrCreateSharedSound(static_cast<uint32_t>(active.index))
                : st.store.GetOrCreateSongSound(pvId,static_cast<uint32_t>(active.index));
            if(soundPtr) {
                st.store.SanitizeSoundInPlace(soundPtr);
                customResult=soundPtr;
            }
            ScheduleBackgroundSave();
        }
    }
    if(needWarmup) WarmupStoredSongDefaults();
    if(customResult) return customResult;
    return originalGetSoundConfig(save,pvId,useGlobalDefault);
}

namespace {
void __fastcall HookLoadSaveData(uintptr_t saveContainer) {
    originalLoadSaveData(saveContainer);
    // LoadSaveData(0x1D7FB0) 传入的是 SaveDataContainer*（比 GetSaveData() 返回的 SaveData* 小 0x0C 字节），
    // 绝不可直接对其施加 save_offsets::* 偏移，必须通过 CallGetSaveData() 获取真实 SaveData*。
    const uintptr_t save=CallGetSaveData();
    if(!save) return;
    bool needWarmup=false;
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        SeedDefaultSoundFromSave(save);
        st.saveLoaded=false;
        EnsureLoadedLocked(save);
        needWarmup=st.needSongDefaultsWarmup;
        if(!st.loadedFromDisk) {
            int32_t scope=0;
            if(ReadAt(save+save_offsets::kScope,scope)) {
                st.activeSlot=FromNativeScope(scope);
                st.expectedNativeScope=scope;
                st.store.SetActiveSlot(st.activeSlot);
            }
        } else if(st.settings.enabled) {
            st.expectedNativeScope=NativeScopeFor(st.activeSlot);
            WriteAt(save+save_offsets::kScope,st.expectedNativeScope);
        }
    }
    if(needWarmup) WarmupStoredSongDefaults();
}

void __fastcall HookSaveSaveData(uintptr_t saveContainer) {
    const uintptr_t save=CallGetSaveData();
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        if(save && st.settings.enabled) {
            // 保证写入原生存档的 scope 值始终合法（0..3），且写入真实 SaveData*（避免破坏共通套装 C 尾部内存）。
            WriteAt(save+save_offsets::kScope,NativeScopeFor(st.activeSlot));
        }
    }
    originalSaveSaveData(saveContainer);
    auto& st=State();
    std::lock_guard lock(st.configMutex);
    const fs::path path=ResolveSaveFilePath();
    if(!path.empty() && st.saveLoaded) {
        std::error_code ec;
        if(st.store.IsDirty() || fs::exists(path,ec)) {
            const bool ok=st.store.SaveAtomic(path);
            st.hasPendingSaveResult=true;
            st.lastSaveOk=ok;
            EmitLog(ok?"随游戏存档同步写入扩展存档。":"随游戏存档同步写入扩展存档失败。");
        }
    }
}
} // 结束匿名命名空间，导出后三枚 MASM 跳板目标实现。

extern "C" uint8_t __fastcall HookCycleCustomizeScopeImpl() {
    bool isExecJump=false;
    {
        std::lock_guard lock(State().configMutex);
        isExecJump=State().executingCustomizeJump && State().pendingCustomizeJump.has_value();
    }
    if(!isExecJump && CallIsAnyPlaylistMode()) return 0;
    const uintptr_t save=CallGetSaveData();
    bool delegateVanilla=false;
    bool needWarmup=false;
    uint8_t result=0;
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        if(st.executingCustomizeJump && st.pendingCustomizeJump.has_value()) {
            const ActiveSlot target=*st.pendingCustomizeJump;
            st.pendingCustomizeJump.reset();
            const bool disableAfter=st.pendingDisableAfterCustomizeJump;
            st.pendingDisableAfterCustomizeJump=false;
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
            if(disableAfter) {
                st.settings.enabled=false;
            }
            if(target!=st.activeSlot) {
                SyncSaveScopeAndNotify(save,target);
                st.pendingSongSelectRefresh=true;
                result=1;
            } else if(disableAfter) {
                const int32_t vanillaScope=NativeScopeFor(target);
                st.expectedNativeScope=vanillaScope;
                if(save) WriteAt(save+save_offsets::kScope,vanillaScope);
                ++st.slotGeneration;
                st.pendingSongSelectRefresh=true;
            }
        } else if(!st.settings.enabled) {
            delegateVanilla=true;
        } else {
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
            const int total=st.settings.sharedSlots+st.settings.songSlots;
            if(total>1) {
                const bool reverse=(GetAsyncKeyState(VK_SHIFT)&0x8000)!=0;
                const ActiveSlot prev=st.activeSlot;
                const ActiveSlot next=CycleSlot(prev,reverse?-1:1,st.settings.sharedSlots,st.settings.songSlots);
                if(next!=prev) {
                    SyncSaveScopeAndNotify(save,next);
                    st.pendingSongSelectRefresh=true;
                    result=1;
                }
            }
        }
    }
    if(needWarmup) WarmupStoredSongDefaults();
    if(!delegateVanilla) return result;

    const uint8_t changed=originalCycleScope();
    auto& st=State();
    std::lock_guard lock(st.configMutex);
    int32_t scope=0;
    if(save && ReadAt(save+save_offsets::kScope,scope)) {
        st.activeSlot=FromNativeScope(scope);
        st.expectedNativeScope=scope;
        ++st.slotGeneration;
    }
    return changed;
}

extern "C" void __fastcall HookApplySongOutfitImpl(uintptr_t work,int32_t pvId,uintptr_t overrideTable) {
    bool needWarmup=false;
    if(overrideTable==0) {
        const uintptr_t save=CallGetSaveData();
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        if(st.settings.enabled && save) {
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
            int32_t actualScope=0;
            if(ReadAt(save+save_offsets::kScope,actualScope) && actualScope!=st.expectedNativeScope) {
                const bool reverse=(GetAsyncKeyState(VK_SHIFT)&0x8000)!=0;
                const ActiveSlot next=CycleSlot(st.activeSlot,reverse?-1:1,st.settings.sharedSlots,st.settings.songSlots);
                SyncSaveScopeAndNotify(save,next);
            }
        }
    }
    if(needWarmup) WarmupStoredSongDefaults();
    originalApplySongOutfit(work,pvId,overrideTable);
}

extern "C" void __fastcall HookPvSelSetScopeUiImpl(uintptr_t panel,int32_t scope) {
    bool shouldInvalidate=false;
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        if(panel && st.settings.enabled && st.lastUiSlotGeneration!=st.slotGeneration) {
            // 先更新代数标志并解锁，再在锁外刷新面板与调用原生函数，避免 PvSelSetScopeUiSlow -> ApplySongOutfit 重入自死锁。
            st.lastUiSlotGeneration=st.slotGeneration;
            shouldInvalidate=true;
        }
    }
    if(shouldInvalidate) {
        WriteAt(panel+pv_selector::kPanelLastScope,int32_t{-1});
    }
    originalPvSelSetScopeUi(panel,scope);
}

namespace {
void SafeRefreshPvSelector(uintptr_t base,uintptr_t selector,int32_t pvId,int32_t nativeScope) {
    __try {
        reinterpret_cast<PvSelApplyOutfitFn>(base+rva::kPvSelApplyOutfit)(selector,pvId);
        const uintptr_t panel=reinterpret_cast<PvSelGetPanelFn>(base+rva::kPvSelGetPanel)(selector+pv_selector::kPanelWrapper);
        if(panel) {
            WriteAt(panel+pv_selector::kPanelLastScope,int32_t{-1});
            HookPvSelSetScopeUiImpl(panel,nativeScope);
            reinterpret_cast<PvSelSetPanelPvFn>(base+rva::kPvSelSetPanelPv)(panel,pvId);
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) {}
}

// 在 FT UI 选曲控制帧安全复用原生 F4 切槽后的服装应用与 UI 刷新链（0x140204BF3..0x140204C52），必须在 configMutex 锁外调用。
bool SafeRefreshPvSelPs4(uintptr_t base,uintptr_t selector,int32_t pvId) {
    if(!base || !selector || pvId<=0 || !originalApplySongOutfit) return false;
    for(const uintptr_t rvaAddr:{rva::kGetPvDb,rva::kGetPvEntry,rva::kPvSelPs4GetPerformerCount,rva::kPvSelPs4RefreshScopeUi}) {
        if(!IsExecutable(base+rvaAddr)) return false;
    }
    __try {
        originalApplySongOutfit(base+rva::kOutfitWork,pvId,0);
        const uintptr_t pvDb=reinterpret_cast<GetPvDbFn>(base+rva::kGetPvDb)();
        if(!pvDb) return false;
        const uintptr_t entry=reinterpret_cast<GetPvEntryFn>(base+rva::kGetPvEntry)(pvDb,pvId);
        if(!entry) return false;
        const uint64_t count=reinterpret_cast<GetPerformerCountFn>(base+rva::kPvSelPs4GetPerformerCount)(entry);
        reinterpret_cast<PvSelPs4RefreshScopeUiFn>(base+rva::kPvSelPs4RefreshScopeUi)(
            selector+pv_sel_ps4::kCommonMenu,count,selector+pv_sel_ps4::kScopeUiData,1);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void SafeCallSceneChangeScope(uintptr_t fnAddr,uintptr_t scene) {
    if(!IsExecutable(fnAddr) || !scene) return;
    __try {
        reinterpret_cast<SceneChangeScopeFn>(fnAddr)(scene);
    } __except(EXCEPTION_EXECUTE_HANDLER) {}
}

void CommitPendingCustomizeJumpDirectly(uintptr_t save) {
    auto& st=State();
    std::lock_guard lock(st.configMutex);
    if(!st.pendingCustomizeJump.has_value()) return;
    const ActiveSlot target=*st.pendingCustomizeJump;
    st.pendingCustomizeJump.reset();
    const bool disableAfter=st.pendingDisableAfterCustomizeJump;
    st.pendingDisableAfterCustomizeJump=false;
    EnsureLoadedLocked(save);
    if(disableAfter) st.settings.enabled=false;
    SyncSaveScopeAndNotify(save,target);
    st.pendingSongSelectRefresh=true;
}

uint8_t __fastcall HookCustomizeCtrl(uintptr_t controller) {
    const uint8_t ret=originalCustomizeCtrl(controller);
    auto& st=State();
    uintptr_t base=0;
    {
        std::lock_guard lock(st.configMutex);
        if(!st.pendingCustomizeJump.has_value()) return ret;
        base=st.base;
    }
    if(!base || !controller) return ret;

    uintptr_t waitVtbl=0;
    int32_t waitDispState=0;
    const bool waitScreenActive=
        ReadAt(base+rva::kTaskWaitScreen,waitVtbl)
        && waitVtbl==base+rva::kTaskWaitScreenVtable
        && ReadAt(base+rva::kTaskWaitScreen+task_wait_screen::kDispState,waitDispState)
        && waitDispState!=0;
    if(waitScreenActive) return ret;

    int32_t mProc=0,sProc=0;
    uint8_t mShift=0,sShift=0;
    ReadAt(base+mode_info::kProc,mProc);
    ReadAt(base+mode_info::kShift,mShift);
    ReadAt(base+mode_info::kSubProc,sProc);
    ReadAt(base+mode_info::kSubShift,sShift);
    if(mProc!=ModeProc::Ctrl || sProc!=ModeProc::Ctrl || mShift!=0 || sShift!=0) return ret;

    uintptr_t overrideTable=0;
    ReadAt(controller+customize_controller::kOverrideTable,overrideTable);
    if(overrideTable!=0 || CallIsAnyPlaylistMode()) {
        std::lock_guard lock(st.configMutex);
        st.pendingCustomizeJump.reset();
        st.pendingDisableAfterCustomizeJump=false;
        return ret;
    }

    uintptr_t manager=0,mgrVtbl=0,head=0,node=0,target=0;
    int32_t transition=-1;
    if(!ReadAt(controller+customize_controller::kSceneManager,manager) || !manager
        || !ReadAt(manager,mgrVtbl) || mgrVtbl!=base+rva::kSceneManagerVtable
        || !ReadAt(manager+scene_manager::kTreeHead,head)
        || !ReadAt(manager+scene_manager::kCurrentNode,node) || !node || node==head
        || !ReadAt(manager+scene_manager::kTargetNode,target) || target!=head
        || !ReadAt(manager+scene_manager::kTransition,transition) || transition!=scene_manager::kTransitionIdle) {
        return ret;
    }

    int32_t sceneKey=-1;
    uintptr_t scene=0,sceneController=0;
    if(!ReadAt(node+scene_manager::kNodeKey,sceneKey)
        || !ReadAt(node+scene_manager::kNodeScene,scene) || !scene
        || !ReadAt(scene+customize_scene::kController,sceneController) || sceneController!=controller) {
        return ret;
    }

    if(sceneKey==SceneKey::Loading) return ret;
    if(sceneKey==SceneKey::Finish || sceneKey==SceneKey::Tshirt || sceneKey==SceneKey::Config) {
        const uintptr_t save=CallGetSaveData();
        CommitPendingCustomizeJumpDirectly(save);
        return ret;
    }

    uintptr_t onChangeScopeRva=0;
    uintptr_t stateOffset=0;
    switch(sceneKey) {
    case SceneKey::TopMenu:
        onChangeScopeRva=rva::kSceneTopMenuChangeScope;
        stateOffset=customize_scene::kTopMenuState;
        break;
    case SceneKey::Module:
        onChangeScopeRva=rva::kSceneModuleChangeScope;
        stateOffset=customize_scene::kModuleState;
        break;
    case SceneKey::Hairstyle:
        onChangeScopeRva=rva::kSceneHairstyleChangeScope;
        stateOffset=customize_scene::kHairstyleState;
        break;
    case SceneKey::Item:
        onChangeScopeRva=rva::kSceneItemChangeScope;
        stateOffset=customize_scene::kItemState;
        break;
    case SceneKey::Sound:
        onChangeScopeRva=rva::kSceneSoundChangeScope;
        stateOffset=customize_scene::kSoundState;
        break;
    default:
        return ret;
    }

    uintptr_t header=0,stateMgr=0;
    uint8_t headerVisible=0;
    int32_t internalState=-1;
    if(!ReadAt(controller+customize_controller::kHeader,header) || !header
        || !ReadAt(header,headerVisible) || headerVisible==0
        || !ReadAt(scene+stateOffset,stateMgr) || !stateMgr
        || !ReadAt(stateMgr+customize_scene::kStateInternal,internalState) || internalState!=0) {
        return ret;
    }
    if(sceneKey==SceneKey::Module) {
        int32_t popup=0;
        if(!ReadAt(scene+customize_scene::kModulePopup,popup) || popup!=-1) return ret;
    }

    {
        std::lock_guard lock(st.configMutex);
        if(!st.pendingCustomizeJump.has_value()) return ret;
        st.executingCustomizeJump=true;
    }
    SafeCallSceneChangeScope(base+onChangeScopeRva,scene);
    {
        std::lock_guard lock(st.configMutex);
        st.executingCustomizeJump=false;
    }
    return ret;
}

uint8_t __fastcall HookPvSelCtrl(uintptr_t selector) {
    const uint8_t ret=originalPvSelCtrl(selector);
    bool doRefresh=false;
    uintptr_t base=0;
    int32_t nativeScope=0;
    bool hasPendingJump=false;
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        hasPendingJump=st.pendingJumpSlot.has_value() && st.settings.enabled;
    }
    const uintptr_t save=hasPendingJump?CallGetSaveData():0;
    {
        auto& st=State();
        std::lock_guard lock(st.configMutex);
        if(st.pendingJumpSlot && st.settings.enabled) {
            const ActiveSlot jump=*st.pendingJumpSlot;
            st.pendingJumpSlot.reset();
            EnsureLoadedLocked(save);
            const ActiveSlot clamped=ClampActiveSlot(jump,st.settings.sharedSlots,st.settings.songSlots);
            SyncSaveScopeAndNotify(save,clamped);
            nativeScope=st.expectedNativeScope;
            base=st.base;
            doRefresh=true;
            st.pendingSongSelectRefresh=false;
        } else if(st.pendingSongSelectRefresh) {
            uintptr_t controller=0;
            if(st.base) ReadAt(st.base+rva::kCustomizeTask+customize_task::kController,controller);
            if(controller==0) {
                st.pendingSongSelectRefresh=false;
                nativeScope=st.expectedNativeScope;
                base=st.base;
                doRefresh=true;
            }
        }
    }
    if(doRefresh && selector && base) {
        int32_t state=0,pvId=0;
        if(ReadAt(selector+pv_selector::kState,state)
            && (state==pv_selector::kStateIdle || state==pv_selector::kStateConfirmWindow)
            && ReadAt(selector+pv_selector::kPvId,pvId) && pvId>0) {
            SafeRefreshPvSelector(base,selector,pvId,nativeScope);
        }
    }
    return ret;
}

uint8_t __fastcall HookPvSelPs4Ctrl(uintptr_t selector) {
    auto& st=State();
    if(selector) {
        st.activePvSelPs4.store(selector,std::memory_order_release);
        st.activePvSelPs4Tick.store(GetTickCount64(),std::memory_order_release);
    }
    const uint8_t ret=originalPvSelPs4Ctrl(selector);

    bool hasPendingJump=false;
    bool doRefresh=false;
    uintptr_t base=0;
    ActiveSlot refreshedSlot{};
    {
        std::lock_guard lock(st.configMutex);
        hasPendingJump=st.pendingJumpSlot.has_value() && st.settings.enabled;
    }
    const uintptr_t save=hasPendingJump?CallGetSaveData():0;
    {
        std::lock_guard lock(st.configMutex);
        if(st.pendingJumpSlot && st.settings.enabled) {
            const ActiveSlot jump=*st.pendingJumpSlot;
            st.pendingJumpSlot.reset();
            EnsureLoadedLocked(save);
            const ActiveSlot clamped=ClampActiveSlot(jump,st.settings.sharedSlots,st.settings.songSlots);
            SyncSaveScopeAndNotify(save,clamped);
            base=st.base;
            refreshedSlot=clamped;
            doRefresh=true;
            st.pendingSongSelectRefresh=false;
        } else if(st.pendingSongSelectRefresh) {
            uintptr_t controller=0;
            if(st.base) ReadAt(st.base+rva::kCustomizeTask+customize_task::kController,controller);
            if(controller==0) {
                st.pendingSongSelectRefresh=false;
                base=st.base;
                refreshedSlot=st.activeSlot;
                doRefresh=true;
            }
        }
    }
    if(doRefresh && selector && base && !CallIsPs4PlaylistMode() && !CallIsPs4SurvivalMode()) {
        int32_t state68=0,state6C=0;
        const int32_t pvId=ResolvePvSelPs4PvId(selector);
        const bool stateOk=ReadAt(selector+pv_sel_ps4::kConfirmState,state68)
            && ReadAt(selector+pv_sel_ps4::kState,state6C)
            && (state6C==pv_sel_ps4::kStateIdle || state6C==pv_sel_ps4::kConfirmSetup
                || state6C==pv_sel_ps4::kConfirmWindow || state68==pv_sel_ps4::kConfirmWindow);
        if(stateOk && pvId>0) {
            const bool ok=SafeRefreshPvSelPs4(base,selector,pvId);
            char msg[192]{};
            std::snprintf(msg,sizeof(msg),
                "[FT UI] 选曲页已切换槽位并刷新原生预览：ok=%d pv=%d kind=%d idx=%d",
                ok?1:0,pvId,static_cast<int>(refreshedSlot.kind),refreshedSlot.index);
            EmitLog(msg);
        }
    }

    if(selector && st.base && IsFutureToneMode()) {
        int32_t state68=0,state6C=0,rawPv=0,altPv=0,mCur=0,sCur=0,sNext=0;
        ReadAt(selector+pv_sel_ps4::kConfirmState,state68);
        ReadAt(selector+pv_sel_ps4::kState,state6C);
        const int32_t pvId=ResolvePvSelPs4PvId(selector,&rawPv,&altPv);
        ReadAt(st.base+mode_info::kCurrent,mCur);
        ReadAt(st.base+mode_info::kSubCurrent,sCur);
        ReadAt(st.base+mode_info::kSubNext,sNext);
        const bool isPl=CallIsPs4PlaylistMode();
        const bool isSurv=CallIsPs4SurvivalMode();
        char buf[256]{};
        std::snprintf(buf,sizeof(buf),
            "[FT UI] PVselPS4 状态变更：state68=%d state6C=%d pv=%d rawPv=%d altPv=%d mode=%d sub=%d next=%d playlist=%d survival=%d",
            state68,state6C,pvId,rawPv,altPv,mCur,sCur,sNext,isPl?1:0,isSurv?1:0);
        std::string line(buf);
        bool changed=false;
        {
            std::lock_guard lock(st.ftDiagMutex);
            if(line!=st.lastFtSongDiag) {
                st.lastFtSongDiag=line;
                changed=true;
            }
        }
        if(changed) EmitLog(line);
    }
    return ret;
}

uint8_t __fastcall HookPvSelPs4Dest(uintptr_t selector) {
    auto& st=State();
    uintptr_t expected=selector;
    if(selector) {
        st.activePvSelPs4.compare_exchange_strong(expected,0,std::memory_order_acq_rel);
    } else {
        st.activePvSelPs4.store(0,std::memory_order_release);
    }
    st.activePvSelPs4Tick.store(0,std::memory_order_release);
    return originalPvSelPs4Dest(selector);
}

bool ReadLanguageDirectory(uintptr_t image,char* output) {
    __try {
        const unsigned char expected[]={0xE8,0xF6,0xF4,0x08,0x00};
        if(std::memcmp(reinterpret_cast<const void*>(image+rva::kGetLanguageDirectoryCall),expected,sizeof(expected))) return false;
        const char* directory=reinterpret_cast<GetLanguageDirFn>(image+rva::kGetLanguageDirectory)();
        if(!directory) return false;
        for(size_t n=0;n<32;++n) { output[n]=directory[n]; if(!output[n]) return true; }
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
    return false;
}

std::string ReadMsvcStringSafe(uintptr_t strAddr) {
    if(!strAddr) return {};
    uint64_t len=0,cap=0;
    if(!ReadAt(strAddr+16,len) || !ReadAt(strAddr+24,cap) || len==0 || len>512 || cap<len) return {};
    uintptr_t bufAddr=strAddr;
    if(cap>=16) {
        if(!ReadAt(strAddr,bufAddr) || !bufAddr) return {};
    }
    std::string out(static_cast<size_t>(len),'\0');
    SIZE_T got=0;
    if(!ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(bufAddr),out.data(),static_cast<SIZE_T>(len),&got) || got!=len) {
        return {};
    }
    while(!out.empty() && out.back()=='\0') out.pop_back();
    return out;
}

bool CallGetTableRange(uintptr_t fnAddr,uintptr_t& outBegin,uintptr_t& outEnd) {
    outBegin=outEnd=0;
    if(!IsExecutable(fnAddr)) return false;
    __try {
        const uintptr_t tbl=reinterpret_cast<uintptr_t(__fastcall*)()>(fnAddr)();
        if(!tbl) return false;
        outBegin=*reinterpret_cast<const uintptr_t*>(tbl);
        outEnd=*reinterpret_cast<const uintptr_t*>(tbl+8);
        return outBegin!=0 && outEnd>outBegin;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        outBegin=outEnd=0;
        return false;
    }
}

int CallGetSongPerformerCount(uintptr_t base,int32_t pvId) {
    if(!base || pvId<=0) return 1;
    if(!IsExecutable(base+rva::kGetPvDb) || !IsExecutable(base+rva::kGetPvEntry) || !IsExecutable(base+rva::kGetPerformerCount)) {
        return 1;
    }
    __try {
        const uintptr_t pvDb=reinterpret_cast<GetPvDbFn>(base+rva::kGetPvDb)();
        if(!pvDb) return 1;
        const uintptr_t entry=reinterpret_cast<GetPvEntryFn>(base+rva::kGetPvEntry)(pvDb,pvId);
        if(!entry) return 1;
        const uint64_t count=reinterpret_cast<GetPerformerCountFn>(base+rva::kGetPerformerCount)(entry);
        if(count<1) return 1;
        if(count>CustomizeSet::kPerformerSlots) return static_cast<int>(CustomizeSet::kPerformerSlots);
        return static_cast<int>(count);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return 1;
    }
}

bool ReadNativeSlotEquipSafe(uintptr_t save,int32_t pvId,int32_t performer,ModuleEquip& out) {
    if(!save || !originalGetSlotConfigConst) return false;
    __try {
        const void* ptr=originalGetSlotConfigConst(save,pvId,performer);
        if(!ptr) return false;
        std::memcpy(&out,ptr,sizeof(ModuleEquip));
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void EnsureNameCachesLoaded() {
    auto& st=State();
    if(!st.supported || !st.base) return;
    bool needModules=false,needItems=false;
    {
        std::lock_guard lock(st.nameCacheMutex);
        needModules=st.moduleNameCache.empty();
        needItems=st.itemNameCache.empty();
    }
    if(!needModules && !needItems) return;

    if(needModules) {
        uintptr_t begin=0,end=0;
        if(CallGetTableRange(st.base+rva::kGetModuleTable,begin,end)
            && (end-begin)%0xC0u==0 && (end-begin)/0xC0u<=65536u) {
            std::unordered_map<int32_t,std::string> map;
            map.reserve(static_cast<size_t>((end-begin)/0xC0u));
            for(uintptr_t cur=begin;cur<end;cur+=0xC0u) {
                int32_t id=-1;
                if(!ReadAt(cur,id) || id<0) continue;
                std::string name=ReadMsvcStringSafe(cur+0x80);
                if(!name.empty()) map.emplace(id,std::move(name));
            }
            if(!map.empty()) {
                std::lock_guard lock(st.nameCacheMutex);
                if(st.moduleNameCache.empty()) st.moduleNameCache=std::move(map);
            }
        }
    }

    if(needItems) {
        uintptr_t begin=0,end=0;
        if(CallGetTableRange(st.base+rva::kGetCustomizeItemTable,begin,end)
            && (end-begin)%0x68u==0 && (end-begin)/0x68u<=65536u) {
            std::unordered_map<int32_t,std::string> map;
            map.reserve(static_cast<size_t>((end-begin)/0x68u));
            for(uintptr_t cur=begin;cur<end;cur+=0x68u) {
                int32_t id=-1;
                if(!ReadAt(cur,id) || id<0) continue;
                std::string name=ReadMsvcStringSafe(cur+0x10);
                if(!name.empty()) map.emplace(id,std::move(name));
            }
            if(!map.empty()) {
                std::lock_guard lock(st.nameCacheMutex);
                if(st.itemNameCache.empty()) st.itemNameCache=std::move(map);
            }
        }
    }
}

std::string LookupModuleName(int32_t id) {
    if(id<0) return {};
    auto& st=State();
    std::lock_guard lock(st.nameCacheMutex);
    const auto it=st.moduleNameCache.find(id);
    if(it!=st.moduleNameCache.end()) return it->second;
    return "#"+std::to_string(id);
}

std::string LookupItemName(int32_t id) {
    if(id<0) return {};
    auto& st=State();
    std::lock_guard lock(st.nameCacheMutex);
    const auto it=st.itemNameCache.find(id);
    if(it!=st.itemNameCache.end()) return it->second;
    return "#"+std::to_string(id);
}
}

NativeBridge& Bridge() {
    static NativeBridge* b=new NativeBridge;
    return *b;
}

void NativeBridge::Log(const std::string& message) const {
    if(logCallback) logCallback(message);
}

void NativeBridge::Initialize() {
    auto& st=State();
    st.supported=false;
    st.inputReady=false;
    st.base=reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr,path,32768);
    if(fs::path(path).filename()!=L"DivaMegaMix.exe") {
        st.isGameHost=false;
        st.inputReady=true;
        st.diagnostic="当前为独立预览或验证宿主，已禁用游戏内存 Hook。";
        return;
    }
    st.isGameHost=true;
    if(!VerifyGameBuild(st.base)) {
        st.diagnostic="游戏构建与已核查 PC 1.03（TimeDateStamp=1666920875, SizeOfImage=602353664）不符，已安全停用全部原生 Hook。";
        Log(st.diagnostic);
        return;
    }

    // 校验 GetInputState 尾部签名（保留前序 Mod 的 Detours 跳板）。
    const unsigned char inputSig[]={0x4C,0x8B,0x05,0,0,0,0,0x4D,0x85,0xC0,0x74,0x35,0x4C,0x63,0xC9,0x48,0xB8,0,0,0,0,0,0,0,0,0x49,0x8B,0x48,0x08,0x49,0x2B,0x08,0x48,0xF7,0xE9};
    unsigned char inputTail[sizeof(inputSig)]{};
    SIZE_T got=0;
    if(!ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(st.base+rva::kGetInputState),inputTail,sizeof(inputTail),&got)
        || got!=sizeof(inputTail) || std::memcmp(inputTail+25,inputSig+25,10)!=0) {
        st.diagnostic="输入函数签名校验失败，已停用原生 Hook。";
        Log(st.diagnostic);
        return;
    }

    // 校验 0x1D5F40 jmp 跳转桩指向 0xE5B6340。
    uint8_t jmpOpcode=0;
    int32_t jmpRel=0;
    if(!ReadAt(st.base+rva::kGetSoundConfigThunk,jmpOpcode) || jmpOpcode!=0xE9 || !ReadAt(st.base+rva::kGetSoundConfigThunk+1,jmpRel)
        || (rva::kGetSoundConfigThunk+5+static_cast<intptr_t>(jmpRel))!=static_cast<intptr_t>(rva::kGetSoundConfigTarget)) {
        st.diagnostic="音效配置获取器跳转桩校验失败，已停用原生 Hook。";
        Log(st.diagnostic);
        return;
    }

    for(auto rvaAddr:{rva::kGetSlotConfig,rva::kGetSlotConfigConst,rva::kGetSoundConfigTarget,
                      rva::kLoadSaveData,rva::kSaveSaveData,rva::kCycleCustomizeScope,
                      rva::kApplySongOutfit,rva::kCustomizeControllerCtrl,rva::kPvSelectorSwitchCtrl,rva::kPvSelSetScopeUi}) {
        if(!IsExecutable(st.base+rvaAddr)) {
            st.diagnostic="目标 Hook 入口内存不可执行，已停用原生 Hook。";
            Log(st.diagnostic);
            return;
        }
    }

    originalInput=reinterpret_cast<InputFn>(st.base+rva::kGetInputState);
    originalGetSlotConfig=reinterpret_cast<GetSlotConfigFn>(st.base+rva::kGetSlotConfig);
    originalGetSlotConfigConst=reinterpret_cast<GetSlotConfigConstFn>(st.base+rva::kGetSlotConfigConst);
    originalGetSoundConfig=reinterpret_cast<GetSoundConfigFn>(st.base+rva::kGetSoundConfigTarget);
    originalLoadSaveData=reinterpret_cast<LoadSaveDataFn>(st.base+rva::kLoadSaveData);
    originalSaveSaveData=reinterpret_cast<SaveSaveDataFn>(st.base+rva::kSaveSaveData);
    originalCycleScope=reinterpret_cast<CycleCustomizeScopeFn>(st.base+rva::kCycleCustomizeScope);
    originalApplySongOutfit=reinterpret_cast<ApplySongOutfitFn>(st.base+rva::kApplySongOutfit);
    originalCustomizeCtrl=reinterpret_cast<CustomizeCtrlFn>(st.base+rva::kCustomizeControllerCtrl);
    originalPvSelCtrl=reinterpret_cast<PvSelSwitchCtrlFn>(st.base+rva::kPvSelectorSwitchCtrl);
    originalPvSelSetScopeUi=reinterpret_cast<PvSelSetScopeUiFn>(st.base+rva::kPvSelSetScopeUi);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&originalInput),HookInput);
    DetourAttach(reinterpret_cast<PVOID*>(&originalGetSlotConfig),reinterpret_cast<PVOID>(ThunkGetSlotConfig));
    DetourAttach(reinterpret_cast<PVOID*>(&originalGetSlotConfigConst),reinterpret_cast<PVOID>(ThunkGetSlotConfigConst));
    DetourAttach(reinterpret_cast<PVOID*>(&originalGetSoundConfig),reinterpret_cast<PVOID>(ThunkGetSoundConfig));
    DetourAttach(reinterpret_cast<PVOID*>(&originalLoadSaveData),HookLoadSaveData);
    DetourAttach(reinterpret_cast<PVOID*>(&originalSaveSaveData),HookSaveSaveData);
    DetourAttach(reinterpret_cast<PVOID*>(&originalCycleScope),reinterpret_cast<PVOID>(ThunkCycleCustomizeScope));
    DetourAttach(reinterpret_cast<PVOID*>(&originalApplySongOutfit),reinterpret_cast<PVOID>(ThunkApplySongOutfit));
    DetourAttach(reinterpret_cast<PVOID*>(&originalCustomizeCtrl),HookCustomizeCtrl);
    DetourAttach(reinterpret_cast<PVOID*>(&originalPvSelCtrl),HookPvSelCtrl);
    DetourAttach(reinterpret_cast<PVOID*>(&originalPvSelSetScopeUi),reinterpret_cast<PVOID>(ThunkPvSelSetScopeUi));
    const LONG commit=DetourTransactionCommit();
    if(commit!=NO_ERROR) {
        originalInput=nullptr;
        st.diagnostic="Detours Hook 事务提交失败，错误码="+std::to_string(commit);
        Log(st.diagnostic);
        return;
    }

    {
        std::lock_guard lock(st.workerMutex);
        st.workerStop=false;
        st.saveWorker=std::thread(SaveWorkerProc);
    }

    // 附加可选 PS4 Future Tone UI 选曲实例跟踪 Hook（独立事务，不影响 NSW 原生 11 枚核心 Hook）。
    if(IsExecutable(st.base+rva::kPvSelPs4Ctrl) && IsExecutable(st.base+rva::kPvSelPs4Dest)) {
        originalPvSelPs4Ctrl=reinterpret_cast<PvSelPs4CtrlFn>(st.base+rva::kPvSelPs4Ctrl);
        originalPvSelPs4Dest=reinterpret_cast<PvSelPs4DestFn>(st.base+rva::kPvSelPs4Dest);
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(reinterpret_cast<PVOID*>(&originalPvSelPs4Ctrl),HookPvSelPs4Ctrl);
        DetourAttach(reinterpret_cast<PVOID*>(&originalPvSelPs4Dest),HookPvSelPs4Dest);
        if(DetourTransactionCommit()==NO_ERROR) {
            st.ps4HooksAttached=true;
        } else {
            originalPvSelPs4Ctrl=nullptr;
            originalPvSelPs4Dest=nullptr;
            Log("[FT UI] 附加 PVselPS4Ctrl/Dest Hook 事务失败，已保持 NSW 核心 Hook 正常运行。");
        }
    }

    st.inputReady=true;
    st.supported=true;
    st.diagnostic=st.ps4HooksAttached
        ? "已核对 PC 1.03 构建并挂载全部 11 个核心 Hook 及 PS4 FT UI 选曲跟踪 Hook（含自定义快速定位、输入隔离与独立存档）。"
        : "已核对 PC 1.03 构建并挂载全部 11 个链式 Hook（含自定义快速定位、输入隔离与独立存档）。";
    Log(st.diagnostic);
}

void NativeBridge::Shutdown() {
    auto& st=State();
    {
        std::lock_guard lock(st.workerMutex);
        st.workerStop=true;
    }
    st.workerCv.notify_all();
    if(st.saveWorker.joinable()) st.saveWorker.join();

    std::lock_guard cfgLock(st.configMutex);
    const fs::path path=ResolveSaveFilePath();
    if(!path.empty() && st.saveLoaded && st.store.IsDirty()) {
        st.store.SaveAtomic(path);
    }
}

std::string NativeBridge::CurrentLanguage() const {
    const auto& st=State();
    char dir[32]{};
    if(!st.supported || !st.base || !ReadLanguageDirectory(st.base,dir)) return {};
    const std::string path(dir);
    const auto slash=path.find_last_of('/');
    if(slash==std::string::npos) return {};
    const auto lang=path.substr(slash+1);
    for(const auto* valid:{"jp","en","cn","tw","kr","fr","ge","it","sp"}) {
        if(lang==valid) return lang;
    }
    return {};
}

void NativeBridge::ApplySettings(const ModSettings& settings) {
    auto& st=State();
    const uintptr_t save=st.supported?CallGetSaveData():0;
    uintptr_t controller=0;
    if(st.supported && st.base) ReadAt(st.base+rva::kCustomizeTask+customize_task::kController,controller);

    bool needWarmup=false;
    {
        std::lock_guard lock(st.configMutex);
        if(save) {
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
        }
        const bool wasEnabled=st.settings.enabled && !st.pendingDisableAfterCustomizeJump;
        const ActiveSlot prevSlot=st.activeSlot;
        const ActiveSlot clamped=ClampActiveSlot(prevSlot,settings.sharedSlots,settings.songSlots);

        if(controller!=0 && st.supported) {
            if(settings.enabled) {
                st.settings=settings;
                st.pendingDisableAfterCustomizeJump=false;
                if(clamped!=prevSlot || !wasEnabled) {
                    // 自定义中必须先保留当前 activeSlot，让 OnChangeScope 提交旧槽修改后再切到目标槽。
                    st.pendingCustomizeJump=clamped;
                } else if(st.pendingCustomizeJump) {
                    *st.pendingCustomizeJump=ClampActiveSlot(*st.pendingCustomizeJump,settings.sharedSlots,settings.songSlots);
                }
            } else {
                const bool pendingExtended=st.pendingCustomizeJump && st.pendingCustomizeJump->IsExtended();
                const ActiveSlot vanillaSlot=FromNativeScope(NativeScopeFor(prevSlot));
                st.settings=settings;
                if(wasEnabled && (prevSlot.IsExtended() || pendingExtended)) {
                    // 临时保持 enabled 仅此 1 帧，由 OnChangeScope 先提交扩展槽位再平滑重载回原生槽位。
                    st.settings.enabled=true;
                    st.pendingCustomizeJump=vanillaSlot;
                    st.pendingDisableAfterCustomizeJump=true;
                } else {
                    st.pendingCustomizeJump.reset();
                    st.pendingDisableAfterCustomizeJump=false;
                    st.settings.enabled=false;
                    st.activeSlot=vanillaSlot;
                    st.expectedNativeScope=NativeScopeFor(vanillaSlot);
                    if(save) WriteAt(save+save_offsets::kScope,st.expectedNativeScope);
                    ++st.slotGeneration;
                    st.pendingSongSelectRefresh=true;
                }
            }
        } else {
            st.settings=settings;
            st.pendingCustomizeJump.reset();
            st.pendingDisableAfterCustomizeJump=false;
            if(settings.enabled) {
                st.activeSlot=clamped;
                st.store.SetActiveSlot(clamped);
                st.expectedNativeScope=NativeScopeFor(clamped);
                if(save) WriteAt(save+save_offsets::kScope,st.expectedNativeScope);
                ++st.slotGeneration;
                if(clamped!=prevSlot || !wasEnabled) {
                    st.pendingSongSelectRefresh=true;
                }
            } else if(wasEnabled && save) {
                // 关闭拓展：立即回退到当前对应的原生有效槽位，不改动后台扩展数据。
                const int32_t vanillaScope=NativeScopeFor(prevSlot);
                const ActiveSlot vanillaSlot=FromNativeScope(vanillaScope);
                st.expectedNativeScope=vanillaScope;
                st.activeSlot=vanillaSlot;
                WriteAt(save+save_offsets::kScope,vanillaScope);
                ++st.slotGeneration;
                st.pendingSongSelectRefresh=true;
            }
        }
    }
    if(needWarmup) WarmupStoredSongDefaults();
}

RuntimeSnapshot NativeBridge::ReadSnapshot() const {
    auto& st=State();
    RuntimeSnapshot snap;
    snap.isGameHost=st.isGameHost;
    snap.supported=st.supported;
    snap.inputReady=st.inputReady;
    {
        std::lock_guard lock(st.configMutex);
        snap.enabled=st.settings.enabled;
        snap.activeSlot=st.activeSlot;
        snap.visibleSharedSlots=st.settings.sharedSlots;
        snap.visibleSongSlots=st.settings.songSlots;
        const auto stats=st.store.GetStats(st.settings.sharedSlots,st.settings.songSlots);
        snap.storedSharedCount=stats.storedSharedCount;
        snap.hiddenSharedCount=stats.hiddenSharedCount;
        snap.storedSongCount=stats.storedSongCount;
        snap.hiddenSongCount=stats.hiddenSongCount;
        snap.saveDirty=st.store.IsDirty();
        snap.hasPendingSaveResult=st.hasPendingSaveResult;
        snap.lastSaveOk=st.lastSaveOk;
        snap.saveFilePath=Utf8(st.saveFilePath.wstring());
        snap.diagnostic=st.diagnostic;
    }
    if(st.supported && st.base) {
        uintptr_t waitVtbl=0;
        int32_t waitDispState=0;
        const bool waitScreenActive=
            ReadAt(st.base+rva::kTaskWaitScreen,waitVtbl)
            && waitVtbl==st.base+rva::kTaskWaitScreenVtable
            && ReadAt(st.base+rva::kTaskWaitScreen+task_wait_screen::kDispState,waitDispState)
            && waitDispState!=0;
        uintptr_t helpTaskPtr=0;
        int32_t helpTaskActive=0;
        snap.helpScreenActive=
            (ReadAt(st.base+rva::kHelpTaskPtr,helpTaskPtr) && helpTaskPtr!=0)
            || (ReadAt(st.base+rva::kHelpTaskActive,helpTaskActive) && helpTaskActive!=0);

        int32_t mCur=0,mProc=0,sCur=0,sNext=0,sProc=0;
        uint8_t mShift=0,sShift=0;
        ReadAt(st.base+mode_info::kCurrent,mCur);
        ReadAt(st.base+mode_info::kProc,mProc);
        ReadAt(st.base+mode_info::kShift,mShift);
        ReadAt(st.base+mode_info::kSubCurrent,sCur);
        ReadAt(st.base+mode_info::kSubNext,sNext);
        ReadAt(st.base+mode_info::kSubProc,sProc);
        ReadAt(st.base+mode_info::kSubShift,sShift);
        const bool outerIdle=(mProc==ModeProc::Ctrl && sProc==ModeProc::Ctrl && mShift==0 && sShift==0);

        uintptr_t controller=0;
        ReadAt(st.base+rva::kCustomizeTask+customize_task::kController,controller);

        snap.futureToneUi=IsFutureToneMode();

        uintptr_t pvSel=0;
        int32_t pvState=0,pvConfirmState=0,pvId=0;
        if(snap.futureToneUi) {
            // FT UI 下 ps4.dll 向 kPvSelectorSwitch 写入了假缓冲区，严禁读取，改用 PVselPS4Ctrl 捕获的真实实例。
            pvSel=ActivePvSelPs4();
            if(pvSel) {
                ReadAt(pvSel+pv_sel_ps4::kConfirmState,pvConfirmState);
                ReadAt(pvSel+pv_sel_ps4::kState,pvState);
                pvId=ResolvePvSelPs4PvId(pvSel);
            }
        } else {
            ReadAt(st.base+rva::kPvSelectorSwitch,pvSel);
            if(pvSel) {
                ReadAt(pvSel+pv_selector::kState,pvState);
                ReadAt(pvSel+pv_selector::kPvId,pvId);
            }
        }
        snap.currentPvId=pvId;

        if(controller!=0) {
            if(pvId<=0) {
                int32_t sourcePv=0;
                if(ReadAt(controller+customize_controller::kSourcePvId,sourcePv) && sourcePv>0) {
                    snap.currentPvId=sourcePv;
                }
            }
            uintptr_t overrideTable=0;
            ReadAt(controller+customize_controller::kOverrideTable,overrideTable);
            snap.isPlaylist=(overrideTable!=0 || CallIsAnyPlaylistMode());

            uintptr_t header=0,manager=0,mgrVtbl=0,head=0,node=0;
            uint8_t headerVisible=0;
            int32_t sceneKey=-1;
            const bool headerReady=ReadAt(controller+customize_controller::kHeader,header)
                && header!=0 && ReadAt(header,headerVisible) && headerVisible!=0;
            const bool sceneValid=ReadAt(controller+customize_controller::kSceneManager,manager)
                && manager!=0 && ReadAt(manager,mgrVtbl) && mgrVtbl==st.base+rva::kSceneManagerVtable
                && ReadAt(manager+scene_manager::kTreeHead,head)
                && ReadAt(manager+scene_manager::kCurrentNode,node) && node!=0 && node!=head
                && ReadAt(node+scene_manager::kNodeKey,sceneKey)
                && (sceneKey==SceneKey::TopMenu || sceneKey==SceneKey::Module
                    || sceneKey==SceneKey::Hairstyle || sceneKey==SceneKey::Item
                    || sceneKey==SceneKey::Sound);
            snap.inCustomization=(!waitScreenActive && outerIdle && !snap.isPlaylist && headerReady && sceneValid);
            snap.inSongSelect=false;

            if(snap.futureToneUi) {
                char buf[256]{};
                std::snprintf(buf,sizeof(buf),
                    "[FT UI] CustomizeSel 状态变更：scene=%d headerVis=%u pv=%d playlist=%d outerIdle=%d inCust=%d mode=%d sub=%d next=%d",
                    sceneKey,static_cast<unsigned>(headerVisible),snap.currentPvId,snap.isPlaylist?1:0,
                    outerIdle?1:0,snap.inCustomization?1:0,mCur,sCur,sNext);
                std::string line(buf);
                bool changed=false;
                {
                    std::lock_guard lock(st.ftDiagMutex);
                    if(line!=st.lastFtCustDiag) {
                        st.lastFtCustDiag=line;
                        changed=true;
                    }
                }
                if(changed) EmitLog(line);
            }
        } else if(snap.futureToneUi) {
            snap.inCustomization=false;
            const bool ps4Survival=CallIsPs4SurvivalMode();
            const bool ps4Playlist=CallIsPs4PlaylistMode();
            snap.isPlaylist=ps4Playlist;
            const bool pvSelActiveState=(pvState==pv_sel_ps4::kStateIdle
                || pvState==pv_sel_ps4::kConfirmSetup
                || pvState==pv_sel_ps4::kConfirmWindow
                || pvConfirmState==pv_sel_ps4::kConfirmWindow);
            snap.inSongSelect=(!waitScreenActive && outerIdle && !ps4Survival && !ps4Playlist
                && pvSel!=0 && pvSelActiveState && pvId>0);
        } else {
            snap.inCustomization=false;
            snap.isPlaylist=false;

            int32_t visiblePvid=-1;
            int32_t member=0;
            if(pvSel && ReadAt(st.base+rva::kVisiblePvidMember,member)
                && member>=pv_selector::kVisiblePvidBias && member<=pv_selector::kVisiblePvidMemberMax) {
                int32_t vp=-1;
                if(ReadAt(pvSel+static_cast<intptr_t>(member)-pv_selector::kVisiblePvidBias,vp)
                    && vp>0 && vp<10000000) {
                    visiblePvid=vp;
                }
            }
            const bool normalSongSelect=(sCur==ModeSub::PvSel && sNext==ModeSub::PlaylistSel);
            const bool playlistSongPicker=(sCur==ModeSub::PlaylistSel && sNext==ModeSub::Game && visiblePvid>0 && visiblePvid==pvId);
            const bool pvSelActiveState=(pvState==pv_selector::kStateIdle
                || (normalSongSelect && (pvState==pv_selector::kStateConfirmSetup || pvState==pv_selector::kStateConfirmWindow)));
            snap.inSongSelect=(!waitScreenActive && outerIdle && mCur==Mode::Game && pvSel!=0
                && pvSelActiveState && pvId>0 && (normalSongSelect || playlistSongPicker));
        }

        snap.gameLanguage=CurrentLanguage();
        const uintptr_t save=CallGetSaveData();
        if(save) ReadAt(save+save_offsets::kScope,snap.nativeScope);
    }
    return snap;
}

bool NativeBridge::HasStoredShared(uint32_t slotIndex) const {
    return State().store.HasStoredSharedData(slotIndex);
}

bool NativeBridge::HasStoredSong(int32_t pvId,uint32_t slotIndex) const {
    return State().store.HasStoredSongData(pvId,slotIndex);
}

SlotEquipPreview NativeBridge::ReadSlotEquipPreview(ActiveSlot slot,int32_t pvId) const {
    SlotEquipPreview out{};
    auto& st=State();
    if(!st.supported || !st.base) return out;
    EnsureNameCachesLoaded();

    auto fillPerformer=[&](int idx,const ModuleEquip& eq) {
        auto& view=out.performers[static_cast<size_t>(idx)];
        view.moduleId=eq.moduleId>=0?eq.moduleId:0;
        view.moduleName=LookupModuleName(view.moduleId);
        // items[0..3]: 头/脸/胸/背；items[4]: 发型。
        for(size_t p=0;p<4;++p) {
            if(eq.items[p]>=0) {
                view.accessoryIds[p]=eq.items[p];
                view.accessoryNames[p]=LookupItemName(eq.items[p]);
            }
        }
        if(eq.items[4]>=0) {
            view.hairstyleId=eq.items[4];
            view.hairstyleName=LookupItemName(eq.items[4]);
        }
    };

    if(slot.kind==SlotKind::Shared) {
        out.performerCount=1;
        if(slot.index>=0 && slot.index<3) {
            const uintptr_t save=CallGetSaveData();
            if(!save) return out;
            ModuleEquip eq{};
            const uintptr_t addr=save+save_offsets::kCommonSets+static_cast<uintptr_t>(slot.index)*save_offsets::kCustomizeSetSize;
            if(ReadAt(addr,eq) && eq.moduleId>=0) {
                fillPerformer(0,eq);
                out.hasData=true;
            }
        } else if(slot.index>=3) {
            const uint32_t idx=static_cast<uint32_t>(slot.index);
            if(!st.store.HasStoredSharedData(idx)) return out;
            if(const ModuleEquip* eq=st.store.FindSharedModule(idx,0)) {
                fillPerformer(0,*eq);
                out.hasData=true;
            }
        }
    } else {
        if(pvId<=0) return out;
        out.performerCount=CallGetSongPerformerCount(st.base,pvId);
        if(slot.index==0) {
            const uintptr_t save=CallGetSaveData();
            int32_t scope=0;
            if(!save || !ReadAt(save+save_offsets::kScope,scope) || scope!=3) return out;
            for(int p=0;p<out.performerCount;++p) {
                ModuleEquip eq{};
                if(ReadNativeSlotEquipSafe(save,pvId,p,eq)) {
                    fillPerformer(p,eq);
                    out.hasData=true;
                }
            }
        } else if(slot.index>=1) {
            const uint32_t idx=static_cast<uint32_t>(slot.index);
            if(!st.store.HasStoredSongData(pvId,idx)) return out;
            for(int p=0;p<out.performerCount;++p) {
                if(const ModuleEquip* eq=st.store.FindSongModule(pvId,idx,static_cast<uint32_t>(p))) {
                    fillPerformer(p,*eq);
                    out.hasData=true;
                }
            }
        }
    }
    return out;
}

void NativeBridge::RequestSelectSlot(ActiveSlot slot) {
    auto& st=State();
    const uintptr_t save=st.supported?CallGetSaveData():0;
    uintptr_t controller=0;
    if(st.supported && st.base) ReadAt(st.base+rva::kCustomizeTask+customize_task::kController,controller);
    bool needWarmup=false;
    {
        std::lock_guard lock(st.configMutex);
        if(save) {
            EnsureLoadedLocked(save);
            needWarmup=st.needSongDefaultsWarmup;
        }
        const ActiveSlot clamped=ClampActiveSlot(slot,st.settings.sharedSlots,st.settings.songSlots);
        if(controller!=0 && st.supported) {
            if(st.settings.enabled && !st.pendingDisableAfterCustomizeJump) {
                if(clamped!=st.activeSlot || st.pendingCustomizeJump.has_value()) {
                    st.pendingCustomizeJump=clamped;
                    st.pendingDisableAfterCustomizeJump=false;
                }
            }
        } else {
            SyncSaveScopeAndNotify(save,clamped);
            st.pendingJumpSlot=clamped;
        }
    }
    if(needWarmup) WarmupStoredSongDefaults();
}

bool NativeBridge::TriggerManualSave() {
    auto& st=State();
    const uintptr_t save=st.supported?CallGetSaveData():0;
    std::lock_guard lock(st.configMutex);
    if(save) EnsureLoadedLocked(save);
    const fs::path path=ResolveSaveFilePath();
    if(path.empty()) return false;
    const bool ok=st.store.SaveAtomic(path);
    st.hasPendingSaveResult=true;
    st.lastSaveOk=ok;
    EmitLog(ok?"手动写入扩展存档成功："+Utf8(path.wstring()):"手动写入扩展存档失败："+Utf8(path.wstring()));
    return ok;
}

namespace detail {
HookTestPointers GetThunkEntryPointsForTest() {
    return HookTestPointers{
        reinterpret_cast<void*>(ThunkGetSlotConfig),
        reinterpret_cast<void*>(ThunkGetSlotConfigConst),
        reinterpret_cast<void*>(ThunkGetSoundConfig),
        reinterpret_cast<void*>(ThunkCycleCustomizeScope),
        reinterpret_cast<void*>(ThunkApplySongOutfit),
        reinterpret_cast<void*>(ThunkPvSelSetScopeUi),
    };
}

void SetTestOriginalsForUnitTests(const HookTestPointers& originals) {
    originalGetSlotConfig=reinterpret_cast<GetSlotConfigFn>(originals.getSlotConfig);
    originalGetSlotConfigConst=reinterpret_cast<GetSlotConfigConstFn>(originals.getSlotConfigConst);
    originalGetSoundConfig=reinterpret_cast<GetSoundConfigFn>(originals.getSoundConfig);
    originalCycleScope=reinterpret_cast<CycleCustomizeScopeFn>(originals.cycleScope);
    originalApplySongOutfit=reinterpret_cast<ApplySongOutfitFn>(originals.applySongOutfit);
    originalPvSelSetScopeUi=reinterpret_cast<PvSelSetScopeUiFn>(originals.pvSelSetScopeUi);
}

void SetTestStateForUnitTests(const ModSettings& settings,ActiveSlot slot) {
    auto& st=State();
    std::lock_guard lock(st.configMutex);
    st.settings=settings;
    st.activeSlot=slot;
    st.expectedNativeScope=NativeScopeFor(slot);
    st.saveLoaded=true;
    ++st.slotGeneration;
}
}
}
