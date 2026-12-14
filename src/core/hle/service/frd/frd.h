// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include "common/common_types.h"
#include "core/hle/service/service.h"

namespace Core {
class System;
struct TimingEventType;
} // namespace Core

namespace Kernel {
class Event;
}

namespace Service::FRD {

struct FriendKey {
    u32 friend_id;
    u32 unknown;
    u64 friend_code;

private:
    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & friend_id;
        ar & unknown;
        ar & friend_code;
    }
    friend class boost::serialization::access;
};

struct MyPresence {
    u8 unknown[0x12C];

private:
    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & unknown;
    }
    friend class boost::serialization::access;
};

struct Profile {
    u8 region;
    u8 country;
    u8 area;
    u8 language;
    u8 platform;
    INSERT_PADDING_BYTES(0x3);
};
static_assert(sizeof(Profile) == 0x8, "Profile has incorrect size");

struct Game {
    u64 title_id;
    u16 version;
    INSERT_PADDING_BYTES(0x6);
};
static_assert(sizeof(Game) == 0x10, "Game has incorrect size");

struct ScreenName {
    // 20 bytes according to 3dbrew
    std::array<char16_t, 10> name;
};
static_assert(sizeof(ScreenName) == 0x14, "ScreenName has incorrect size");

struct Comment {
    // 32 bytes according to 3dbrew
    std::array<char16_t, 16> name;
};
static_assert(sizeof(Comment) == 0x20, "Comment has incorrect size");

struct FriendPresence {
    std::array<u8, 0x2C> presence{};
    u8 is_presence_loaded = 0;
    u8 has_sent_invitation = 0;
    u8 found = 0;
    u8 padding = 0;
};
static_assert(sizeof(FriendPresence) == 0x30, "FriendPresence has incorrect size");

struct EventNotification {
    u8 type = 0;
    std::array<u8, 7> padding{};
    FriendKey friend_key{};
};
static_assert(sizeof(EventNotification) == 0x18, "EventNotification has incorrect size");

struct GameAuthenticationData {
    u32 nasc_result = 0;
    u32 http_status_code = 0;
    std::array<char, 0x20> server_address{};
    u16 server_port = 0;
    std::array<u8, 6> padding{};
    std::array<char, 0x100> auth_token{};
    u64 server_time = 0;
};
static_assert(sizeof(GameAuthenticationData) == 0x138, "GameAuthenticationData has incorrect size");

struct ServiceLocatorData {
    u32 nasc_result = 0;
    u32 http_status_code = 0;
    std::array<char, 0x80> service_host{};
    std::array<char, 0x100> service_token{};
    u8 status_data = 0;
    std::array<u8, 7> padding{};
    u64 server_time = 0;
};
static_assert(sizeof(ServiceLocatorData) == 0x198, "ServiceLocatorData has incorrect size");

class Module final {
public:
    explicit Module(Core::System& system);
    ~Module();

    struct AsyncState {
        std::atomic<bool> alive{true};
        std::mutex mutex;
        std::deque<std::shared_ptr<Kernel::Event>> pending_signals;
    };

    class Interface : public ServiceFramework<Interface> {
    public:
        Interface(std::shared_ptr<Module> frd, const char* name, u32 max_session);
        ~Interface();

    protected:
        void GetMyPresence(Kernel::HLERequestContext& ctx);
        void GetFriendKeyList(Kernel::HLERequestContext& ctx);
        void GetFriendProfile(Kernel::HLERequestContext& ctx);
        void GetFriendAttributeFlags(Kernel::HLERequestContext& ctx);
        void GetMyFriendKey(Kernel::HLERequestContext& ctx);
        void GetMyScreenName(Kernel::HLERequestContext& ctx);
        void GetMyMii(Kernel::HLERequestContext& ctx);
        void GetMyProfile(Kernel::HLERequestContext& ctx);
        void GetMyComment(Kernel::HLERequestContext& ctx);
        void GetMyFavoriteGame(Kernel::HLERequestContext& ctx);
        void GetMyPlayingGame(Kernel::HLERequestContext& ctx);
        void GetMyPreference(Kernel::HLERequestContext& ctx);
        void GetMyLocalAccountId(Kernel::HLERequestContext& ctx);
        void GetMyNcPrincipalId(Kernel::HLERequestContext& ctx);
        void GetMyPassword(Kernel::HLERequestContext& ctx);
        void GetFriendPresence(Kernel::HLERequestContext& ctx);
        void GetFriendScreenName(Kernel::HLERequestContext& ctx);
        void GetFriendMii(Kernel::HLERequestContext& ctx);
        void GetFriendRelationship(Kernel::HLERequestContext& ctx);
        void GetFriendPlayingGame(Kernel::HLERequestContext& ctx);
        void GetFriendFavoriteGame(Kernel::HLERequestContext& ctx);
        void GetFriendInfo(Kernel::HLERequestContext& ctx);
        void GetFriendComment(Kernel::HLERequestContext& ctx);
        void IsIncludedInFriendList(Kernel::HLERequestContext& ctx);
        void UnscrambleLocalFriendCode(Kernel::HLERequestContext& ctx);
        void UpdateGameModeDescription(Kernel::HLERequestContext& ctx);
        void UpdateGameMode(Kernel::HLERequestContext& ctx);
        void SendInvitation(Kernel::HLERequestContext& ctx);
        void AttachToEventNotification(Kernel::HLERequestContext& ctx);
        void SetNotificationMask(Kernel::HLERequestContext& ctx);
        void GetEventNotification(Kernel::HLERequestContext& ctx);
        void SetClientSdkVersion(Kernel::HLERequestContext& ctx);
        void Login(Kernel::HLERequestContext& ctx);
        void Logout(Kernel::HLERequestContext& ctx);
        void IsOnline(Kernel::HLERequestContext& ctx);
        void HasLoggedIn(Kernel::HLERequestContext& ctx);
        void GetLastResponseResult(Kernel::HLERequestContext& ctx);
        void PrincipalIdToFriendCode(Kernel::HLERequestContext& ctx);
        void FriendCodeToPrincipalId(Kernel::HLERequestContext& ctx);
        void IsValidFriendCode(Kernel::HLERequestContext& ctx);
        void ResultToErrorCode(Kernel::HLERequestContext& ctx);
        void RequestGameAuthentication(Kernel::HLERequestContext& ctx);
        void GetGameAuthenticationData(Kernel::HLERequestContext& ctx);
        void RequestServiceLocator(Kernel::HLERequestContext& ctx);
        void GetServiceLocatorData(Kernel::HLERequestContext& ctx);
        void DetectNatProperties(Kernel::HLERequestContext& ctx);
        void GetNatProperties(Kernel::HLERequestContext& ctx);
        void GetExtendedNatProperties(Kernel::HLERequestContext& ctx);
        void GetServerTimeInterval(Kernel::HLERequestContext& ctx);
        void AllowHalfAwake(Kernel::HLERequestContext& ctx);
        void GetServerTypes(Kernel::HLERequestContext& ctx);

    protected:
        std::shared_ptr<Module> frd;
    };

private:
    void SignalEventAsync(std::shared_ptr<Kernel::Event> event, s64 delay_cycles = 0);
    void PushNotificationLocked(u8 type, const FriendKey& sender);
    u64 ResolveCallerTitleId(Kernel::HLERequestContext& ctx) const;

    FriendKey my_friend_key = {0, 0, 0ull};
    MyPresence my_presence = {};
    bool logged_in = false;

    std::mutex state_mutex;
    Result last_response_result = ResultSuccess;
    GameAuthenticationData game_auth_data = {};
    ServiceLocatorData service_locator_data = {};
    u32 nat_mapping_type = 0;
    u32 nat_filtering_type = 0;
    u32 nat_port_increment = 0;
    u64 server_time_diff_ns = 0;

    std::shared_ptr<Kernel::Event> notification_event;
    u32 notification_mask = 0x1FF;
    std::deque<EventNotification> notifications;
    bool notifications_overflow = false;

    std::shared_ptr<AsyncState> async_state;
    Core::TimingEventType* async_signal_event = nullptr;
    Core::System& system;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        DEBUG_SERIALIZATION_POINT;
        ar & my_friend_key;
        ar & my_presence;
        ar & logged_in;
    }
    friend class boost::serialization::access;
};

void InstallInterfaces(Core::System& system);

} // namespace Service::FRD

SERVICE_CONSTRUCT(Service::FRD::Module)
