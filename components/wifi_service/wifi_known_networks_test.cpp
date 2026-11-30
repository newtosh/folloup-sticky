#include "wifi_known_networks.h"

#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

void Expect(bool condition, const char* name)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", name);
        ++g_failures;
    }
}

void TestMigrateIsIdempotent()
{
    KnownNetworkList list = {};
    Expect(KnownNetworkListMigrateLegacy(&list, "home", "secret"), "migrate once");
    Expect(list.count == 1, "migrate count");
    Expect(std::strcmp(list.items[0].ssid, "home") == 0, "migrate ssid");
    Expect(std::strcmp(list.items[0].password, "secret") == 0, "migrate password");
    Expect(list.items[0].last_connected == 1, "migrate is last-connected");
    Expect(!KnownNetworkListMigrateLegacy(&list, "other", "nope"), "migrate again is a no-op");
    Expect(list.count == 1, "migrate did not append");
    Expect(std::strcmp(list.items[0].ssid, "home") == 0, "original ssid kept");
    Expect(!KnownNetworkListMigrateLegacy(&list, "", "x"), "empty legacy ignored");
}

void TestDedupeUpdatesPasswordOnly()
{
    KnownNetworkList list = {};
    Expect(KnownNetworkListAddOrUpdate(&list, "home", "one") == KnownAddResult::kAdded, "add");
    KnownNetworkListMarkConnected(&list, "home");
    const uint32_t seq = list.items[0].last_connected;
    Expect(KnownNetworkListAddOrUpdate(&list, "home", "two") == KnownAddResult::kUpdated, "update");
    Expect(list.count == 1, "dedupe count");
    Expect(std::strcmp(list.items[0].password, "two") == 0, "password replaced");
    Expect(list.items[0].last_connected == seq, "update does not bump recency");
}

void TestEvictLeastRecent()
{
    KnownNetworkList list = {};
    const char* names[] = {"a", "b", "c", "d", "e"};
    for (const char* name : names) {
        Expect(KnownNetworkListAddOrUpdate(&list, name, "pw") == KnownAddResult::kAdded, name);
        KnownNetworkListMarkConnected(&list, name);
    }
    Expect(list.count == 5, "full");
    Expect(KnownNetworkListAddOrUpdate(&list, "f", "pw") == KnownAddResult::kAdded, "sixth");
    Expect(list.count == 5, "still five");
    Expect(KnownNetworkListFind(&list, "a") < 0, "least recent evicted");
    Expect(KnownNetworkListFind(&list, "f") >= 0, "newcomer stored");
    Expect(KnownNetworkListFind(&list, "b") >= 0, "newer kept");
}

void TestForget()
{
    KnownNetworkList list = {};
    KnownNetworkListAddOrUpdate(&list, "home", "secret");
    KnownNetworkListAddOrUpdate(&list, "cafe", "public");
    Expect(KnownNetworkListForget(&list, "home"), "forget home");
    Expect(list.count == 1, "one left");
    Expect(KnownNetworkListFind(&list, "cafe") == 0, "cafe shifted");
    Expect(!KnownNetworkListForget(&list, "missing"), "forget missing");
}

void TestStrongestAndBootPreference()
{
    KnownNetworkList list = {};
    KnownNetworkListAddOrUpdate(&list, "far", "a");
    KnownNetworkListAddOrUpdate(&list, "near", "b");
    KnownNetworkListMarkConnected(&list, "far");
    const KnownScanHit hits[] = {{"far", -80}, {"near", -40}, {"stranger", -20}};
    Expect(KnownNetworkListSelectForBoot(&list, hits, 3) == KnownNetworkListFind(&list, "far"),
           "boot prefers last-connected even if weaker");
    Expect(KnownNetworkListSelectFailover(&list, hits, 3, "far") ==
               KnownNetworkListFind(&list, "near"),
           "failover skips the failed ssid and takes the strongest known");
    Expect(KnownNetworkListSelectFailover(&list, hits, 3, "near") ==
               KnownNetworkListFind(&list, "far"),
           "failover can still pick the other known network");
    const KnownScanHit only_failed[] = {{"far", -50}};
    Expect(KnownNetworkListSelectFailover(&list, only_failed, 1, "far") < 0,
           "no other known network means give up");
}

void TestRoundTrip()
{
    KnownNetworkList list = {};
    KnownNetworkListMigrateLegacy(&list, "home", "secret");
    KnownNetworkListAddOrUpdate(&list, "cafe", "");
    uint8_t bytes[512];
    size_t written = 0;
    Expect(KnownNetworkListEncode(&list, bytes, sizeof(bytes), &written), "encode");
    KnownNetworkList decoded = {};
    Expect(KnownNetworkListDecode(bytes, written, &decoded), "decode");
    Expect(decoded.count == list.count, "round trip count");
    Expect(std::strcmp(decoded.items[0].password, "secret") == 0, "round trip password");
    Expect(decoded.items[0].last_connected == list.items[0].last_connected, "round trip seq");
    Expect(!KnownNetworkListDecode(bytes, 3, &decoded), "truncated blob rejected");
}

}  // namespace

int main()
{
    TestMigrateIsIdempotent();
    TestDedupeUpdatesPasswordOnly();
    TestEvictLeastRecent();
    TestForget();
    TestStrongestAndBootPreference();
    TestRoundTrip();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("wifi known-network tests passed\n");
    return 0;
}
