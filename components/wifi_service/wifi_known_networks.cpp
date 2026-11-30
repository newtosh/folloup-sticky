#include "wifi_known_networks.h"

#include <cstdint>
#include <cstring>

namespace {

bool CopyBounded(char* dest, size_t dest_size, const char* src)
{
    if (dest == nullptr || dest_size == 0) {
        return false;
    }
    dest[0] = '\0';
    if (src == nullptr || src[0] == '\0') {
        return false;
    }
    const size_t length = std::strlen(src);
    if (length >= dest_size) {
        return false;
    }
    std::memcpy(dest, src, length + 1);
    return true;
}

int LeastRecentIndex(const KnownNetworkList* list)
{
    int chosen = 0;
    for (int index = 1; index < list->count; ++index) {
        if (list->items[index].last_connected < list->items[chosen].last_connected) {
            chosen = index;
        }
    }
    return chosen;
}

int StrongestKnown(const KnownNetworkList* list,
                   const KnownScanHit* hits,
                   int hit_count,
                   const char* skip_ssid)
{
    int best = -1;
    int best_rssi = 0;
    for (int hit = 0; hit < hit_count; ++hit) {
        if (hits[hit].ssid == nullptr) {
            continue;
        }
        if (skip_ssid != nullptr && skip_ssid[0] != '\0' &&
            std::strcmp(hits[hit].ssid, skip_ssid) == 0) {
            continue;
        }
        const int index = KnownNetworkListFind(list, hits[hit].ssid);
        if (index < 0) {
            continue;
        }
        if (best < 0 || hits[hit].rssi > best_rssi) {
            best = index;
            best_rssi = hits[hit].rssi;
        }
    }
    return best;
}

void WriteU32(uint8_t* out, uint32_t value)
{
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
    out[2] = static_cast<uint8_t>(value >> 16);
    out[3] = static_cast<uint8_t>(value >> 24);
}

bool ReadU32(const uint8_t* bytes, size_t length, size_t* offset, uint32_t* value)
{
    if (*offset + 4 > length) {
        return false;
    }
    *value = static_cast<uint32_t>(bytes[*offset]) |
             (static_cast<uint32_t>(bytes[*offset + 1]) << 8) |
             (static_cast<uint32_t>(bytes[*offset + 2]) << 16) |
             (static_cast<uint32_t>(bytes[*offset + 3]) << 24);
    *offset += 4;
    return true;
}

}  // namespace

void KnownNetworkListClear(KnownNetworkList* list)
{
    if (list == nullptr) {
        return;
    }
    std::memset(list, 0, sizeof(*list));
}

bool KnownNetworkListMigrateLegacy(KnownNetworkList* list, const char* ssid, const char* password)
{
    if (list == nullptr || list->count != 0) {
        return false;
    }
    if (KnownNetworkListAddOrUpdate(list, ssid, password == nullptr ? "" : password) !=
        KnownAddResult::kAdded) {
        return false;
    }
    list->items[0].last_connected = 1;
    list->clock = 1;
    return true;
}

KnownAddResult KnownNetworkListAddOrUpdate(KnownNetworkList* list,
                                           const char* ssid,
                                           const char* password)
{
    if (list == nullptr) {
        return KnownAddResult::kRejected;
    }
    char ssid_copy[kKnownSsidMax + 1];
    char password_copy[kKnownPasswordMax + 1];
    if (!CopyBounded(ssid_copy, sizeof(ssid_copy), ssid)) {
        return KnownAddResult::kRejected;
    }
    if (password == nullptr) {
        password = "";
    }
    if (std::strlen(password) > kKnownPasswordMax) {
        return KnownAddResult::kRejected;
    }
    std::memcpy(password_copy, password, std::strlen(password) + 1);

    const int existing = KnownNetworkListFind(list, ssid_copy);
    if (existing >= 0) {
        std::memcpy(list->items[existing].password, password_copy, sizeof(password_copy));
        return KnownAddResult::kUpdated;
    }

    int slot = list->count;
    if (list->count >= kKnownNetworkMax) {
        slot = LeastRecentIndex(list);
    } else {
        ++list->count;
    }
    std::memset(&list->items[slot], 0, sizeof(list->items[slot]));
    std::memcpy(list->items[slot].ssid, ssid_copy, sizeof(ssid_copy));
    std::memcpy(list->items[slot].password, password_copy, sizeof(password_copy));
    return KnownAddResult::kAdded;
}

bool KnownNetworkListForget(KnownNetworkList* list, const char* ssid)
{
    const int index = KnownNetworkListFind(list, ssid);
    if (index < 0) {
        return false;
    }
    for (int next = index + 1; next < list->count; ++next) {
        list->items[next - 1] = list->items[next];
    }
    std::memset(&list->items[list->count - 1], 0, sizeof(list->items[0]));
    --list->count;
    return true;
}

void KnownNetworkListMarkConnected(KnownNetworkList* list, const char* ssid)
{
    const int index = KnownNetworkListFind(list, ssid);
    if (index < 0 || list == nullptr) {
        return;
    }
    if (list->clock == UINT32_MAX) {
        list->clock = 1;
    } else {
        ++list->clock;
    }
    list->items[index].last_connected = list->clock;
}

int KnownNetworkListFind(const KnownNetworkList* list, const char* ssid)
{
    if (list == nullptr || ssid == nullptr) {
        return -1;
    }
    for (int index = 0; index < list->count; ++index) {
        if (std::strcmp(list->items[index].ssid, ssid) == 0) {
            return index;
        }
    }
    return -1;
}

int KnownNetworkListPreferred(const KnownNetworkList* list)
{
    if (list == nullptr) {
        return -1;
    }
    int best = -1;
    uint32_t seq = 0;
    for (int index = 0; index < list->count; ++index) {
        if (list->items[index].last_connected > seq) {
            seq = list->items[index].last_connected;
            best = index;
        }
    }
    return best;
}

int KnownNetworkListSelectForBoot(const KnownNetworkList* list,
                                  const KnownScanHit* hits,
                                  int hit_count)
{
    if (list == nullptr || hits == nullptr || hit_count <= 0) {
        return -1;
    }
    const int preferred = KnownNetworkListPreferred(list);
    if (preferred >= 0) {
        for (int hit = 0; hit < hit_count; ++hit) {
            if (hits[hit].ssid != nullptr &&
                std::strcmp(hits[hit].ssid, list->items[preferred].ssid) == 0) {
                return preferred;
            }
        }
    }
    return StrongestKnown(list, hits, hit_count, nullptr);
}

int KnownNetworkListSelectFailover(const KnownNetworkList* list,
                                   const KnownScanHit* hits,
                                   int hit_count,
                                   const char* failed_ssid)
{
    if (list == nullptr || hits == nullptr || hit_count <= 0) {
        return -1;
    }
    return StrongestKnown(list, hits, hit_count, failed_ssid);
}

bool KnownNetworkListEncode(const KnownNetworkList* list,
                            uint8_t* out,
                            size_t capacity,
                            size_t* written)
{
    if (list == nullptr || out == nullptr || written == nullptr) {
        return false;
    }
    size_t need = 1 + 1 + 4;
    for (int index = 0; index < list->count; ++index) {
        need += 1 + std::strlen(list->items[index].ssid);
        need += 1 + std::strlen(list->items[index].password);
        need += 4;
    }
    if (need > capacity) {
        return false;
    }
    size_t offset = 0;
    out[offset++] = 1;
    out[offset++] = list->count;
    WriteU32(out + offset, list->clock);
    offset += 4;
    for (int index = 0; index < list->count; ++index) {
        const size_t ssid_len = std::strlen(list->items[index].ssid);
        const size_t password_len = std::strlen(list->items[index].password);
        out[offset++] = static_cast<uint8_t>(ssid_len);
        std::memcpy(out + offset, list->items[index].ssid, ssid_len);
        offset += ssid_len;
        out[offset++] = static_cast<uint8_t>(password_len);
        std::memcpy(out + offset, list->items[index].password, password_len);
        offset += password_len;
        WriteU32(out + offset, list->items[index].last_connected);
        offset += 4;
    }
    *written = offset;
    return true;
}

bool KnownNetworkListDecode(const uint8_t* bytes, size_t length, KnownNetworkList* list)
{
    if (bytes == nullptr || list == nullptr || length < 6 || bytes[0] != 1) {
        return false;
    }
    const uint8_t count = bytes[1];
    if (count > kKnownNetworkMax) {
        return false;
    }
    size_t offset = 2;
    uint32_t clock = 0;
    if (!ReadU32(bytes, length, &offset, &clock)) {
        return false;
    }
    KnownNetworkList decoded = {};
    decoded.count = count;
    decoded.clock = clock;
    for (uint8_t index = 0; index < count; ++index) {
        if (offset >= length) {
            return false;
        }
        const uint8_t ssid_len = bytes[offset++];
        if (ssid_len == 0 || ssid_len > kKnownSsidMax || offset + ssid_len > length) {
            return false;
        }
        std::memcpy(decoded.items[index].ssid, bytes + offset, ssid_len);
        offset += ssid_len;
        if (offset >= length) {
            return false;
        }
        const uint8_t password_len = bytes[offset++];
        if (password_len > kKnownPasswordMax || offset + password_len > length) {
            return false;
        }
        std::memcpy(decoded.items[index].password, bytes + offset, password_len);
        offset += password_len;
        if (!ReadU32(bytes, length, &offset, &decoded.items[index].last_connected)) {
            return false;
        }
    }
    *list = decoded;
    return true;
}
