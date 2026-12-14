// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include <cryptopp/sha.h>

#include "common/archives.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/hle/applets/mii_selector.h"
#include "core/hle/ipc_helpers.h"
#include "core/hle/kernel/shared_memory.h"
#include "core/hle/mii.h"
#include "core/hle/service/act/act.h"
#include "core/hle/service/act/act_a.h"
#include "core/hle/service/act/act_errors.h"
#include "core/hle/service/act/act_u.h"
#include "core/hle/service/cfg/cfg.h"
#include "core/openpak_3ds_identity.h"

SERIALIZE_EXPORT_IMPL(Service::ACT::Module)
SERVICE_CONSTRUCT_IMPL(Service::ACT::Module)

namespace Service::ACT {
namespace {

template <typename T>
void WriteLe(std::vector<u8>& dst, std::size_t offset, T value) {
    if (offset + sizeof(T) > dst.size()) {
        return;
    }
    std::memcpy(dst.data() + offset, &value, sizeof(T));
}

void WriteAscii(std::vector<u8>& dst, std::size_t offset, std::size_t max_bytes,
                std::string_view src) {
    if (max_bytes == 0 || offset >= dst.size()) {
        return;
    }
    const std::size_t avail = std::min(max_bytes, dst.size() - offset);
    if (avail > 1) {
        const std::size_t copy_len = std::min(src.size(), avail - 1);
        std::memcpy(dst.data() + offset, src.data(), copy_len);
    }
}

void WriteUtf16(std::vector<u8>& dst, std::size_t offset, std::size_t max_chars_with_nul,
                std::string_view utf8) {
    if (max_chars_with_nul <= 1 || offset >= dst.size()) {
        return;
    }
    std::u16string u16 = Common::UTF8ToUTF16(utf8);
    if (u16.size() > max_chars_with_nul - 1) {
        u16.resize(max_chars_with_nul - 1);
    }
    const std::size_t max_bytes =
        std::min(u16.size() * sizeof(char16_t), dst.size() - offset);
    std::memcpy(dst.data() + offset, u16.data(), max_bytes);
}

std::array<u8, 0x60> ResolveMiiBytes(const std::optional<OpenPak3DSIdentity::Identity>& id) {
    std::array<u8, 0x60> out{};
    if (id && OpenPak3DSIdentity::TryDecodeMiiBytes(*id, out)) {
        return out;
    }
    Mii::ChecksummedMiiData mii{};
    mii.SetMiiData(HLE::Applets::MiiSelector::GetStandardMiiResult().selected_mii_data);
    std::memcpy(out.data(), &mii, sizeof(mii));
    return out;
}

u64 CommonTransferableId(const std::optional<OpenPak3DSIdentity::Identity>& id,
                         const OpenPak3DSIdentity::Device& dev) {
    if (id && id->pid != 0) {
        return 0x0000000100000000ULL | static_cast<u64>(id->pid);
    }
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> hash{};
    CryptoPP::SHA256 sha;
    sha.CalculateDigest(hash.data(), dev.fcdcert.data(), dev.fcdcert.size());
    u64 val = 0;
    std::memcpy(&val, hash.data(), sizeof(val));
    return val;
}

u64 ComputeDeviceHash(const OpenPak3DSIdentity::Device& dev) {
    std::array<u8, CryptoPP::SHA256::DIGESTSIZE> hash{};
    CryptoPP::SHA256 sha;
    sha.Update(dev.fcdcert.data(), dev.fcdcert.size());
    sha.Update(reinterpret_cast<const u8*>(dev.serial.data()), dev.serial.size());
    sha.Final(hash.data());
    u64 val = 0;
    std::memcpy(&val, hash.data(), sizeof(val));
    return val;
}

} // namespace

Module::Module(Core::System& system_) : system(system_) {}

Module::Interface::Interface(std::shared_ptr<Module> act, const char* name)
    : ServiceFramework(name, 3), act(std::move(act)) {}

Module::Interface::~Interface() = default;

void Module::Interface::Initialize(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto sdk_version = rp.Pop<u32>();
    const auto shared_memory_size = rp.Pop<u32>();
    const auto caller_pid = rp.PopPID();
    [[maybe_unused]] const auto shared_memory = rp.PopObject<Kernel::SharedMemory>();

    LOG_DEBUG(Service_ACT,
              "called sdk_version={:08X}, shared_memory_size={:08X}, caller_pid={}",
              sdk_version, shared_memory_size, caller_pid);

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 0);
    rb.Push(ResultSuccess);
}

void Module::Interface::GetErrorCode(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto result = rp.Pop<Result>();

    LOG_DEBUG(Service_ACT, "called result={:08X}", result.raw);

    const u32 error_code = GetACTErrorCode(result);

    IPC::RequestBuilder rb = rp.MakeBuilder(2, 0);
    rb.Push(ResultSuccess);
    rb.Push(error_code);
}

void Module::Interface::GetCommonInfo(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto size = rp.Pop<u32>();
    const auto block_id = rp.Pop<u32>();
    auto& output_buffer = rp.PopMappedBuffer();

    const std::size_t write_size = std::min<std::size_t>(size, output_buffer.GetSize());
    std::vector<u8> data(write_size, 0);

    const bool openpak_on = Settings::values.use_openpak_network.GetValue();
    const auto identity = openpak_on ? OpenPak3DSIdentity::Current() : std::nullopt;
    const bool signed_in = openpak_on && identity.has_value() && identity->pid != 0;
    const auto device = OpenPak3DSIdentity::EnsureDevice();

    switch (block_id) {
    case 0x01: // Number of accounts
    case 0x02: // Current account slot
    case 0x03: // Default account slot
        WriteLe<u8>(data, 0, signed_in ? 1 : 0);
        break;
    case 0x04: // NetworkTimeDifference
        WriteLe<s64>(data, 0, 0);
        break;
    case 0x06: // CommonTransferableIdBase
        WriteLe<u64>(data, 0, CommonTransferableId(identity, device));
        break;
    case 0x22: // IsApplicationUpdateRequired
        WriteLe<u8>(data, 0, 0);
        break;
    case 0x23: // Default account server types
        WriteLe<u8>(data, 0, 0); // NNAS_PRODUCTION
        WriteLe<u8>(data, 1, 0); // 'L'
        WriteLe<u8>(data, 2, 1); // 1 -> "L1"
        WriteLe<u8>(data, 3, 0);
        break;
    case 0x29: // Server environment of default account
        WriteAscii(data, 0, 0x21, "prod");
        WriteAscii(data, 0x21, 0x3, "L1");
        break;
    case 0x2A: // DeviceHash
        WriteLe<u64>(data, 0, ComputeDeviceHash(device));
        break;
    default:
        LOG_WARNING(Service_ACT, "GetCommonInfo unhandled block_id={:#x} size={:#x}", block_id,
                    size);
        break;
    }

    if (write_size > 0) {
        output_buffer.Write(data.data(), 0, data.size());
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(output_buffer);

    LOG_DEBUG(Service_ACT, "GetCommonInfo block_id={:#x} size={} signed_in={}", block_id, size,
              signed_in);
}

void Module::Interface::GetAccountInfo(Kernel::HLERequestContext& ctx) {
    IPC::RequestParser rp(ctx);
    const auto account_slot = rp.Pop<u8>();
    const auto size = rp.Pop<u32>();
    const auto block_id = rp.Pop<u32>();
    auto& output_buffer = rp.PopMappedBuffer();

    const std::size_t write_size = std::min<std::size_t>(size, output_buffer.GetSize());
    std::vector<u8> data(write_size, 0);

    const bool openpak_on = Settings::values.use_openpak_network.GetValue();
    const auto identity = openpak_on ? OpenPak3DSIdentity::Current() : std::nullopt;
    const bool slot_active =
        openpak_on && identity.has_value() && identity->pid != 0 &&
        (account_slot == 0xFE || account_slot == 1);

    if (slot_active) {
        const std::string& nnid = identity->username;
        const std::string& mii_name = !identity->mii_name.empty() ? identity->mii_name : nnid;
        const std::string& country = !identity->country.empty() ? identity->country : "US";
        const u64 transferable_id = 0x0000000100000000ULL | static_cast<u64>(identity->pid);
        auto cfg = Service::CFG::GetModule(act->system);
        const u8 country_code = cfg->GetCountryCode() != 0 ? cfg->GetCountryCode() : 49;
        const u8 state_code = cfg->GetStateCode();

        switch (block_id) {
        case 0x05: // PersistentId
        case 0x0C: // PrincipalId
        case 0x26: // AssignedPrincipalId
            WriteLe<u32>(data, 0, identity->pid);
            break;
        case 0x06: // TransferableIdBase
            WriteLe<u64>(data, 0, transferable_id);
            break;
        case 0x07: { // Mii CFLStoreData (0x60)
            const auto mii = ResolveMiiBytes(identity);
            const std::size_t copy_len = std::min(mii.size(), data.size());
            std::memcpy(data.data(), mii.data(), copy_len);
            break;
        }
        case 0x08: // AccountId
        case 0x15: // AssignedAccountId
            WriteAscii(data, 0, 0x11, nnid);
            break;
        case 0x0A: // BirthDate (u16 year, u8 month, u8 day)
            WriteLe<u16>(data, 0, 1995);
            WriteLe<u8>(data, 2, 1);
            WriteLe<u8>(data, 3, 1);
            break;
        case 0x0B: // Country Name (ASCII, max 2 + NUL)
            WriteAscii(data, 0, 0x3, country);
            break;
        case 0x0E: // IsPasswordCacheEnabled
        case 0x1A: // IsCommitted
        case 0x20: // IsMailAddressValidated
            WriteLe<u8>(data, 0, 1);
            break;
        case 0x0F: // Intentionally empty per 3dbrew
        case 0x13: // Gender
        case 0x14: // LastAuthenticationResult
        case 0x16: // ParentalControlSlotNo
        case 0x1D: // HasEciVirtualAccount
        case 0x1F: // IsMiiUpdated
        case 0x24: // IsServerAccountDeleted
        case 0x25: // MiiImageUrl
        case 0x2D: // IsEnabledReceiveAds
        case 0x2E: // IsOffDeviceAccessEnabled
            break;
        case 0x11: { // Compound account info struct (0xA0)
            WriteLe<u32>(data, 0x00, identity->pid);
            WriteLe<u64>(data, 0x08, transferable_id);
            const auto mii = ResolveMiiBytes(identity);
            if (0x10 + mii.size() <= data.size()) {
                std::memcpy(data.data() + 0x10, mii.data(), mii.size());
            }
            WriteUtf16(data, 0x70, 11, mii_name);
            WriteAscii(data, 0x86, 0x11, nnid);
            WriteLe<u16>(data, 0x98, 1995);
            WriteLe<u8>(data, 0x9A, 1);
            WriteLe<u8>(data, 0x9B, 1);
            WriteLe<u32>(data, 0x9C, identity->pid);
            break;
        }
        case 0x12: // Account server types
            WriteLe<u8>(data, 0, 0);
            WriteLe<u8>(data, 1, 0);
            WriteLe<u8>(data, 2, 1);
            WriteLe<u8>(data, 3, 0);
            break;
        case 0x17: // SimpleAddressId
        case 0x2F: // Translated SimpleAddressId
            WriteLe<u8>(data, 2, state_code);
            WriteLe<u8>(data, 3, country_code);
            break;
        case 0x19: // UtcOffset
            WriteLe<s64>(data, 0, 0);
            break;
        case 0x1B: // Mii Name (UTF-16, 10 chars + NUL = 0x16)
            WriteUtf16(data, 0, 11, mii_name);
            break;
        case 0x1C: // NfsPassword
            WriteAscii(data, 0, 0x11, identity->nex_password);
            break;
        case 0x1E: // TimeZoneId
            WriteAscii(data, 0, 0x41, "UTC");
            break;
        case 0x27: // Account access token state (2 = valid)
            WriteLe<u32>(data, 0, 2);
            break;
        case 0x28: // Account server environment
            WriteAscii(data, 0, 0x21, "prod");
            WriteAscii(data, 0x21, 0x3, "L1");
            break;
        case 0x2B: // FpLocalAccountId
            WriteLe<u8>(data, 0, 1);
            break;
        case 0x2C: // Age
            WriteLe<u16>(data, 0, 25);
            break;
        default:
            LOG_WARNING(Service_ACT, "GetAccountInfo unhandled block_id={:#x} size={:#x}", block_id,
                        size);
            break;
        }
    }

    if (write_size > 0) {
        output_buffer.Write(data.data(), 0, data.size());
    }

    IPC::RequestBuilder rb = rp.MakeBuilder(1, 2);
    rb.Push(ResultSuccess);
    rb.PushMappedBuffer(output_buffer);

    LOG_DEBUG(Service_ACT, "GetAccountInfo slot={:02X} block_id={:#x} size={} active={}",
              account_slot, block_id, size, slot_active);
}

template <class Archive>
void Module::serialize(Archive& ar, const unsigned int) {
    DEBUG_SERIALIZATION_POINT;
}
SERIALIZE_IMPL(Module)

void InstallInterfaces(Core::System& system) {
    auto& service_manager = system.ServiceManager();
    auto act = std::make_shared<Module>(system);
    std::make_shared<ACT_A>(act)->InstallAsService(service_manager);
    std::make_shared<ACT_U>(act)->InstallAsService(service_manager);
}

} // namespace Service::ACT
