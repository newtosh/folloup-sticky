// Captive-portal DNS responder logic, kept free of ESP-IDF dependencies so it can be tested on
// a host. Only OS connectivity-check hosts resolve (to the portal); everything else gets
// NXDOMAIN, so background apps stop opening connections to the portal's tiny web server.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace captive_dns {

enum class Verdict : uint8_t {
    kDrop,      // Not a well-formed standard query; send nothing.
    kAnswerA,   // Captive-check host, A/ANY: one A record pointing at the portal.
    kNoData,    // Captive-check host, other type (AAAA, HTTPS...): NOERROR, no answers.
    kNxDomain,  // Anything else: NXDOMAIN.
};

// Hosts that phones, laptops and browsers fetch to decide "is there a captive portal?". Resolving
// them to the portal is what makes the sign-in sheet pop up; nothing else needs to resolve.
inline constexpr const char* kCaptiveHosts[] = {
    // Apple (iOS / iPadOS / macOS CNA)
    "captive.apple.com", "www.apple.com", "apple.com", "www.appleiphonecell.com",
    "www.itools.info", "www.ibook.info", "www.airport.us", "www.thinkdifferent.us",
    // Android / ChromeOS / Chrome
    "connectivitycheck.gstatic.com", "connectivitycheck.android.com", "clients1.google.com",
    "clients3.google.com", "clients4.google.com", "www.google.com", "play.googleapis.com",
    "www.gstatic.com",
    // Vendor Android builds
    "connectivitycheck.platform.hicloud.com", "connect.rom.miui.com",
    "connectivitycheck.cbg-app.huawei.com",
    // Windows NCSI
    "www.msftconnecttest.com", "msftconnecttest.com", "ipv6.msftconnecttest.com",
    "www.msftncsi.com", "dns.msftncsi.com",
    // Firefox, Linux desktops
    "detectportal.firefox.com", "nmcheck.gnome.org", "connectivity-check.ubuntu.com",
    "network-test.debian.org",
};

inline char Lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool IsCaptiveHost(const char* name)
{
    for (const char* host : kCaptiveHosts) {
        if (std::strcmp(name, host) == 0) {
            return true;
        }
    }
    return false;
}

struct Result {
    Verdict verdict = Verdict::kDrop;
    uint16_t qtype = 0;
    int length = 0;     // Bytes of tx to send (0 for kDrop).
    char name[256] = {};  // Lowercase dotted QNAME without the trailing dot.
};

// Builds the reply to the query in rx[0..len) into tx (tx_size bytes). portal_ip is the portal's
// IPv4 address as 4 bytes in network order.
inline Result BuildResponse(const uint8_t* rx, int len, uint8_t* tx, int tx_size,
                            const uint8_t portal_ip[4])
{
    Result result;
    if (len < 12 || (rx[2] & 0x80) != 0 /* QR: a response */ || (rx[2] & 0x78) != 0 /* opcode */ ||
        ((rx[4] << 8) | rx[5]) < 1 /* QDCOUNT */) {
        return result;
    }

    int p = 12;
    size_t out = 0;
    while (true) {
        if (p >= len) {
            return result;
        }
        const int label = rx[p++];
        if (label == 0) {
            break;
        }
        if ((label & 0xC0) != 0 || p + label > len || out + label + 1 >= sizeof(result.name)) {
            return result;  // compression pointer in a question, overrun, or too long
        }
        if (out > 0) {
            result.name[out++] = '.';
        }
        for (int i = 0; i < label; ++i) {
            result.name[out++] = Lower(static_cast<char>(rx[p++]));
        }
    }
    result.name[out] = '\0';
    if (p + 4 > len) {
        return result;
    }
    result.qtype = static_cast<uint16_t>((rx[p] << 8) | rx[p + 1]);
    const int question_end = p + 4;
    if (question_end + 16 > tx_size) {
        return result;
    }

    const bool captive = IsCaptiveHost(result.name);
    const bool want_a = result.qtype == 1 /* A */ || result.qtype == 255 /* ANY */;
    result.verdict = !captive ? Verdict::kNxDomain : (want_a ? Verdict::kAnswerA : Verdict::kNoData);

    std::memcpy(tx, rx, question_end);  // ID + flags + the first question
    tx[2] = static_cast<uint8_t>(0x80 | 0x04 | (rx[2] & 0x01));  // QR, AA, copy RD
    tx[3] = static_cast<uint8_t>(0x80 | (result.verdict == Verdict::kNxDomain ? 3 : 0));  // RA, RCODE
    tx[4] = 0x00;
    tx[5] = 0x01;  // QDCOUNT = 1 (only the first question is echoed)
    tx[6] = 0x00;
    tx[7] = result.verdict == Verdict::kAnswerA ? 0x01 : 0x00;  // ANCOUNT
    tx[8] = tx[9] = tx[10] = tx[11] = 0x00;  // NSCOUNT, ARCOUNT

    int w = question_end;
    if (result.verdict == Verdict::kAnswerA) {
        const uint8_t answer[] = {
            0xC0, 0x0C,              // NAME: pointer to the question name
            0x00, 0x01, 0x00, 0x01,  // TYPE A, CLASS IN
            0x00, 0x00, 0x00, 0x3C,  // TTL 60 s
            0x00, 0x04,              // RDLENGTH
            portal_ip[0], portal_ip[1], portal_ip[2], portal_ip[3],
        };
        std::memcpy(tx + w, answer, sizeof(answer));
        w += static_cast<int>(sizeof(answer));
    }
    result.length = w;
    return result;
}

inline const char* VerdictName(Verdict verdict)
{
    switch (verdict) {
        case Verdict::kAnswerA: return "A";
        case Verdict::kNoData: return "NODATA";
        case Verdict::kNxDomain: return "NXDOMAIN";
        default: return "DROP";
    }
}

}  // namespace captive_dns
