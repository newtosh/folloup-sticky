#include "epaper_ui/ascii_text.h"

#include <cstring>

namespace epaper_ui {
namespace {

void Set(char* out, int* n, const char* text)
{
    const size_t len = std::strlen(text);
    *n = static_cast<int>(len > 7 ? 7 : len);
    std::memcpy(out, text, static_cast<size_t>(*n));
}

void One(char* out, int* n, char ch)
{
    out[0] = ch;
    *n = 1;
}

bool Decode(std::string_view in, size_t* index, uint32_t* cp)
{
    if (*index >= in.size()) {
        return false;
    }
    const auto byte = static_cast<unsigned char>(in[*index]);
    if (byte < 0x80) {
        *cp = byte;
        *index += 1;
        return true;
    }
    int need = 0;
    uint32_t value = 0;
    if ((byte & 0xE0) == 0xC0) {
        need = 1;
        value = byte & 0x1F;
    } else if ((byte & 0xF0) == 0xE0) {
        need = 2;
        value = byte & 0x0F;
    } else if ((byte & 0xF8) == 0xF0) {
        need = 3;
        value = byte & 0x07;
    } else {
        *index += 1;
        *cp = 0;
        return true;
    }
    if (*index + static_cast<size_t>(need) >= in.size()) {
        *index = in.size();
        *cp = 0;
        return true;
    }
    for (int i = 1; i <= need; ++i) {
        const auto next = static_cast<unsigned char>(in[*index + static_cast<size_t>(i)]);
        if ((next & 0xC0) != 0x80) {
            *index += 1;
            *cp = 0;
            return true;
        }
        value = (value << 6) | (next & 0x3F);
    }
    *index += static_cast<size_t>(need) + 1;
    *cp = value;
    return true;
}

void Fold(uint32_t cp, char* out, int* n)
{
    *n = 0;
    if (cp == 0) {
        return;
    }
    if (cp < 32) {
        if (cp == '\n' || cp == '\r' || cp == '\t') {
            One(out, n, ' ');
        }
        return;
    }
    if (cp < 127) {
        One(out, n, static_cast<char>(cp));
        return;
    }

    switch (cp) {
        case 0x00A0:
        case 0x2000:
        case 0x2001:
        case 0x2002:
        case 0x2003:
        case 0x2004:
        case 0x2005:
        case 0x2006:
        case 0x2007:
        case 0x2008:
        case 0x2009:
        case 0x200A:
        case 0x202F:
        case 0x205F:
        case 0x3000:
            One(out, n, ' ');
            return;
        case 0x00B7:
        case 0x2022:
        case 0x2027:
        case 0x2219:
        case 0x30FB:
            Set(out, n, " - ");
            return;
        case 0x2010:
        case 0x2011:
        case 0x2012:
        case 0x2013:
        case 0x2014:
        case 0x2015:
        case 0x2212:
        case 0xFE58:
        case 0xFE63:
        case 0xFF0D:
            One(out, n, '-');
            return;
        case 0x2026:
            Set(out, n, "...");
            return;
        case 0x2025:
            Set(out, n, "..");
            return;
        case 0x2018:
        case 0x2019:
        case 0x201A:
        case 0x201B:
        case 0x2032:
        case 0xFF07:
            One(out, n, '\'');
            return;
        case 0x201C:
        case 0x201D:
        case 0x201E:
        case 0x201F:
        case 0x2033:
        case 0x00AB:
        case 0x00BB:
        case 0xFF02:
            One(out, n, '"');
            return;
        case 0x00D7:
        case 0x2715:
        case 0x2716:
            One(out, n, 'x');
            return;
        case 0x00F7:
            One(out, n, '/');
            return;
        case 0x00B0:
            Set(out, n, " deg");
            return;
        case 0x2190:
            Set(out, n, "<-");
            return;
        case 0x2192:
            Set(out, n, "->");
            return;
        case 0x00C6:
            Set(out, n, "AE");
            return;
        case 0x00E6:
            Set(out, n, "ae");
            return;
        case 0x00DF:
            Set(out, n, "ss");
            return;
        case 0x00DE:
            Set(out, n, "Th");
            return;
        case 0x00FE:
            Set(out, n, "th");
            return;
        case 0x0152:
            Set(out, n, "OE");
            return;
        case 0x0153:
            Set(out, n, "oe");
            return;
        case 0x00C0:
        case 0x00C1:
        case 0x00C2:
        case 0x00C3:
        case 0x00C4:
        case 0x00C5:
        case 0x0100:
        case 0x0102:
        case 0x0104:
            One(out, n, 'A');
            return;
        case 0x00E0:
        case 0x00E1:
        case 0x00E2:
        case 0x00E3:
        case 0x00E4:
        case 0x00E5:
        case 0x0101:
        case 0x0103:
        case 0x0105:
            One(out, n, 'a');
            return;
        case 0x00C7:
        case 0x0106:
        case 0x0108:
        case 0x010A:
        case 0x010C:
            One(out, n, 'C');
            return;
        case 0x00E7:
        case 0x0107:
        case 0x0109:
        case 0x010B:
        case 0x010D:
            One(out, n, 'c');
            return;
        case 0x00D0:
        case 0x010E:
        case 0x0110:
            One(out, n, 'D');
            return;
        case 0x00F0:
        case 0x010F:
        case 0x0111:
            One(out, n, 'd');
            return;
        case 0x00C8:
        case 0x00C9:
        case 0x00CA:
        case 0x00CB:
        case 0x0112:
        case 0x0114:
        case 0x0116:
        case 0x0118:
        case 0x011A:
            One(out, n, 'E');
            return;
        case 0x00E8:
        case 0x00E9:
        case 0x00EA:
        case 0x00EB:
        case 0x0113:
        case 0x0115:
        case 0x0117:
        case 0x0119:
        case 0x011B:
            One(out, n, 'e');
            return;
        case 0x011C:
        case 0x011E:
        case 0x0120:
        case 0x0122:
            One(out, n, 'G');
            return;
        case 0x011D:
        case 0x011F:
        case 0x0121:
        case 0x0123:
            One(out, n, 'g');
            return;
        case 0x0124:
            One(out, n, 'H');
            return;
        case 0x0125:
            One(out, n, 'h');
            return;
        case 0x00CC:
        case 0x00CD:
        case 0x00CE:
        case 0x00CF:
        case 0x0128:
        case 0x012A:
        case 0x012C:
        case 0x012E:
        case 0x0130:
            One(out, n, 'I');
            return;
        case 0x00EC:
        case 0x00ED:
        case 0x00EE:
        case 0x00EF:
        case 0x0129:
        case 0x012B:
        case 0x012D:
        case 0x012F:
        case 0x0131:
            One(out, n, 'i');
            return;
        case 0x0134:
            One(out, n, 'J');
            return;
        case 0x0135:
            One(out, n, 'j');
            return;
        case 0x0136:
            One(out, n, 'K');
            return;
        case 0x0137:
            One(out, n, 'k');
            return;
        case 0x0139:
        case 0x013B:
        case 0x013D:
        case 0x013F:
        case 0x0141:
            One(out, n, 'L');
            return;
        case 0x013A:
        case 0x013C:
        case 0x013E:
        case 0x0140:
        case 0x0142:
            One(out, n, 'l');
            return;
        case 0x00D1:
        case 0x0143:
        case 0x0145:
        case 0x0147:
            One(out, n, 'N');
            return;
        case 0x00F1:
        case 0x0144:
        case 0x0146:
        case 0x0148:
            One(out, n, 'n');
            return;
        case 0x00D2:
        case 0x00D3:
        case 0x00D4:
        case 0x00D5:
        case 0x00D6:
        case 0x00D8:
        case 0x014C:
        case 0x014E:
        case 0x0150:
            One(out, n, 'O');
            return;
        case 0x00F2:
        case 0x00F3:
        case 0x00F4:
        case 0x00F5:
        case 0x00F6:
        case 0x00F8:
        case 0x014D:
        case 0x014F:
        case 0x0151:
            One(out, n, 'o');
            return;
        case 0x0154:
        case 0x0156:
        case 0x0158:
            One(out, n, 'R');
            return;
        case 0x0155:
        case 0x0157:
        case 0x0159:
            One(out, n, 'r');
            return;
        case 0x015A:
        case 0x015C:
        case 0x015E:
        case 0x0160:
            One(out, n, 'S');
            return;
        case 0x015B:
        case 0x015D:
        case 0x015F:
        case 0x0161:
            One(out, n, 's');
            return;
        case 0x0162:
        case 0x0164:
        case 0x0166:
            One(out, n, 'T');
            return;
        case 0x0163:
        case 0x0165:
        case 0x0167:
            One(out, n, 't');
            return;
        case 0x00D9:
        case 0x00DA:
        case 0x00DB:
        case 0x00DC:
        case 0x0168:
        case 0x016A:
        case 0x016C:
        case 0x016E:
        case 0x0170:
        case 0x0172:
            One(out, n, 'U');
            return;
        case 0x00F9:
        case 0x00FA:
        case 0x00FB:
        case 0x00FC:
        case 0x0169:
        case 0x016B:
        case 0x016D:
        case 0x016F:
        case 0x0171:
        case 0x0173:
            One(out, n, 'u');
            return;
        case 0x0174:
            One(out, n, 'W');
            return;
        case 0x0175:
            One(out, n, 'w');
            return;
        case 0x00DD:
        case 0x0176:
        case 0x0178:
            One(out, n, 'Y');
            return;
        case 0x00FD:
        case 0x00FF:
        case 0x0177:
            One(out, n, 'y');
            return;
        case 0x0179:
        case 0x017B:
        case 0x017D:
            One(out, n, 'Z');
            return;
        case 0x017A:
        case 0x017C:
        case 0x017E:
            One(out, n, 'z');
            return;
        default:
            return;
    }
}

}  // namespace

int FoldCodepoint(uint32_t cp, char* out, int cap)
{
    if (out == nullptr || cap <= 0) {
        return 0;
    }
    char folded[8] = {};
    int count = 0;
    Fold(cp, folded, &count);
    if (count > cap) {
        count = cap;
    }
    if (count > 0) {
        std::memcpy(out, folded, static_cast<size_t>(count));
    }
    return count;
}

void AsciiCursorInit(AsciiCursor* cursor, std::string_view text)
{
    if (cursor == nullptr) {
        return;
    }
    *cursor = {};
    cursor->data = text.data();
    cursor->size = text.size();
}

bool AsciiCursorNext(AsciiCursor* cursor, char* out)
{
    if (cursor == nullptr || out == nullptr) {
        return false;
    }
    if (cursor->pending_pos < cursor->pending_len) {
        *out = cursor->pending[cursor->pending_pos++];
        return true;
    }
    uint32_t cp = 0;
    char folded[8] = {};
    int count = 0;
    while (cursor->index < cursor->size) {
        if (!Decode(std::string_view(cursor->data, cursor->size), &cursor->index, &cp)) {
            return false;
        }
        Fold(cp, folded, &count);
        if (count > 0) {
            break;
        }
    }
    if (count <= 0) {
        return false;
    }
    cursor->pending_len = static_cast<uint8_t>(count);
    cursor->pending_pos = 1;
    std::memcpy(cursor->pending, folded, static_cast<size_t>(count));
    *out = cursor->pending[0];
    return true;
}

}  // namespace epaper_ui
