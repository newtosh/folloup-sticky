#ifndef WIFI_KNOWN_NETWORKS_H_
#define WIFI_KNOWN_NETWORKS_H_

#include <cstddef>
#include <cstdint>

// Up to five remembered stations. Plain bytes so the list can live in PSRAM
// without a constructor, and so host tests don't need ESP-IDF.

inline constexpr int kKnownNetworkMax = 5;
inline constexpr int kKnownSsidMax = 32;
inline constexpr int kKnownPasswordMax = 64;

struct KnownNetwork {
    char ssid[kKnownSsidMax + 1];
    char password[kKnownPasswordMax + 1];
    uint32_t last_connected;  // 0 = never connected; larger = more recent
};

struct KnownNetworkList {
    KnownNetwork items[kKnownNetworkMax];
    uint8_t count;
    uint32_t clock;
};

struct KnownScanHit {
    const char* ssid;
    int rssi;
};

enum class KnownAddResult : uint8_t {
    kRejected = 0,
    kUpdated,
    kAdded,
};

void KnownNetworkListClear(KnownNetworkList* list);

// One-time import of the pre-list ssid/password. No-op if the list already
// has entries or the legacy ssid is empty. Idempotent.
bool KnownNetworkListMigrateLegacy(KnownNetworkList* list,
                                   const char* ssid,
                                   const char* password);

// Existing SSID: replace the password, keep last_connected. New SSID: append,
// or evict the least-recently-connected entry when the list is full.
KnownAddResult KnownNetworkListAddOrUpdate(KnownNetworkList* list,
                                           const char* ssid,
                                           const char* password);

bool KnownNetworkListForget(KnownNetworkList* list, const char* ssid);

void KnownNetworkListMarkConnected(KnownNetworkList* list, const char* ssid);

int KnownNetworkListFind(const KnownNetworkList* list, const char* ssid);

// Index of the most recently connected entry, or -1 if none has connected.
int KnownNetworkListPreferred(const KnownNetworkList* list);

// Boot: the last-connected network if the scan sees it, otherwise the
// strongest known network in the scan. -1 if none of the scan hits are known.
int KnownNetworkListSelectForBoot(const KnownNetworkList* list,
                                  const KnownScanHit* hits,
                                  int hit_count);

// After the current network's retries are used up: strongest other known
// network in the scan. The failed SSID is not chosen again. -1 if none.
int KnownNetworkListSelectFailover(const KnownNetworkList* list,
                                   const KnownScanHit* hits,
                                   int hit_count,
                                   const char* failed_ssid);

bool KnownNetworkListEncode(const KnownNetworkList* list,
                            uint8_t* out,
                            size_t capacity,
                            size_t* written);
bool KnownNetworkListDecode(const uint8_t* bytes, size_t length, KnownNetworkList* list);

#endif  // WIFI_KNOWN_NETWORKS_H_
