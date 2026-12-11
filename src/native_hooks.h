#pragma once
#include "settings.h"
#include "slot_store.h"
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>

namespace diva {
struct RuntimeSnapshot {
    bool isGameHost=false;
    bool supported=false;
    bool inputReady=false;
    bool enabled=true;
    bool futureToneUi=false;
    bool inCustomization=false;
    bool inSongSelect=false;
    bool isPlaylist=false;
    bool helpScreenActive=false;
    int32_t currentPvId=0;
    int32_t nativeScope=0;
    ActiveSlot activeSlot{};
    int visibleSharedSlots=6;
    int visibleSongSlots=2;
    size_t storedSharedCount=0;
    size_t hiddenSharedCount=0;
    size_t storedSongCount=0;
    size_t hiddenSongCount=0;
    bool saveDirty=false;
    bool hasPendingSaveResult=false;
    bool lastSaveOk=true;
    std::string saveFilePath;
    std::string diagnostic;
    std::string gameLanguage;
};

struct PerformerEquipView {
    int32_t moduleId=-1;
    std::string moduleName;
    int32_t hairstyleId=-1;
    std::string hairstyleName;
    std::array<int32_t,4> accessoryIds{-1,-1,-1,-1}; // 0:头 1:脸 2:胸 3:背
    std::array<std::string,4> accessoryNames;
};

struct SlotEquipPreview {
    bool hasData=false;
    int performerCount=1;
    std::array<PerformerEquipView,CustomizeSet::kPerformerSlots> performers{};
};

class NativeBridge {
public:
    std::atomic<bool> captures{false};
    std::function<void(const std::string&)> logCallback;

    void Initialize();
    void Shutdown();

    std::string CurrentLanguage() const;
    void ApplySettings(const ModSettings& settings);

    RuntimeSnapshot ReadSnapshot() const;
    bool HasStoredShared(uint32_t slotIndex) const;
    bool HasStoredSong(int32_t pvId,uint32_t slotIndex) const;
    SlotEquipPreview ReadSlotEquipPreview(ActiveSlot slot,int32_t pvId) const;

    void RequestSelectSlot(ActiveSlot slot);
    bool TriggerManualSave();

private:
    void Log(const std::string& message) const;
};

NativeBridge& Bridge();

namespace detail {
struct HookTestPointers {
    void* getSlotConfig=nullptr;
    void* getSlotConfigConst=nullptr;
    void* getSoundConfig=nullptr;
    void* cycleScope=nullptr;
    void* applySongOutfit=nullptr;
    void* pvSelSetScopeUi=nullptr;
};
HookTestPointers GetThunkEntryPointsForTest();
void SetTestOriginalsForUnitTests(const HookTestPointers& originals);
void SetTestStateForUnitTests(const ModSettings& settings,ActiveSlot slot);
}
}
