#include "epaper_ui/markdown_text.h"

#include <algorithm>
#include <cstring>

#include "epaper_ui/ascii_text.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "render_utils.h"

namespace epaper_ui {
namespace {

constexpr const char* kTag = "markdown_text";
constexpr int kTextCap = 4096;
constexpr int kRunCap = 256;
constexpr int kLineCap = 160;
constexpr int kSliceCap = 24;
constexpr int kHeadingGap = 8;
constexpr int kBulletIndent = 18;
constexpr int kQuoteIndent = 14;
constexpr int kRuleAdvance = 16;

enum Style : uint8_t { kBody = 0, kBold = 1, kHead = 2 };
enum Kind : uint8_t { kKindText = 0, kKindBlank = 1, kKindRule = 2, kKindBullet = 3, kKindNumber = 4, kKindQuote = 5 };

struct Run {
    uint16_t off = 0;
    uint16_t len = 0;
    uint8_t style = kBody;
};

struct Line {
    uint16_t run_start = 0;
    uint8_t run_count = 0;
    uint8_t kind = kKindText;
    uint8_t advance = 0;
    uint8_t text_dy = 0;
    uint8_t indent = 0;
    char marker[4] = {};
};

struct Slab {
    char text[kTextCap] = {};
    uint16_t text_len = 0;
    Run runs[kRunCap] = {};
    uint16_t run_count = 0;
    Line lines[kLineCap] = {};
    uint16_t line_count = 0;
    int total_height = 0;
    design::TypographyRole body_role = design::TypographyRole::kBody;
    int line_gap = 0;
    bool saw_content = false;
};

Slab* s_slab = nullptr;
bool s_alloc_logged = false;

design::TypographyRole BoldRole(design::TypographyRole body)
{
    switch (body) {
        case design::TypographyRole::kLabelLarge:
        case design::TypographyRole::kLabelLargeBold:
            return design::TypographyRole::kLabelLargeBlack;
        case design::TypographyRole::kLabelMedium:
        case design::TypographyRole::kLabelMediumBold:
            return design::TypographyRole::kLabelMediumBlack;
        default:
            return design::TypographyRole::kLabelSmallBlack;
    }
}

design::TypographyRole RoleFor(uint8_t style, design::TypographyRole body)
{
    if (style == kHead) {
        return design::TypographyRole::kHeadingH3;
    }
    if (style == kBold) {
        return BoldRole(body);
    }
    return body;
}

bool EnsureSlab()
{
    if (s_slab != nullptr) {
        return true;
    }
    s_slab = static_cast<Slab*>(
        heap_caps_malloc(sizeof(Slab), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (s_slab == nullptr) {
        if (!s_alloc_logged) {
            ESP_LOGE(kTag, "Markdown slab alloc failed");
            s_alloc_logged = true;
        }
        return false;
    }
    return true;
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

const char* EmojiTag(uint32_t cp)
{
    switch (cp) {
        case 0x2705:
        case 0x2714:
        case 0x1F44D:
            return "[ok]";
        case 0x274C:
        case 0x2716:
            return "[x]";
        case 0x26A0:
            return "[!]";
        case 0x1F4A1:
            return "[idea]";
        case 0x1F3A4:
            return "[mic]";
        default:
            return nullptr;
    }
}

bool IsEmoji(uint32_t cp)
{
    if (EmojiTag(cp) != nullptr) {
        return true;
    }
    if (cp >= 0x1F000 && cp <= 0x1FAFF) {
        return true;
    }
    if (cp >= 0x2600 && cp <= 0x27BF) {
        return true;
    }
    return cp >= 0x1F1E6 && cp <= 0x1F1FF;
}

bool IsEmojiMod(uint32_t cp)
{
    return cp == 0xFE0E || cp == 0xFE0F || (cp >= 0x1F3FB && cp <= 0x1F3FF);
}

bool AppendRaw(char* dst, uint16_t* len, int cap, const char* src, int n)
{
    if (n <= 0 || static_cast<int>(*len) > cap - n) {
        return false;
    }
    std::memcpy(dst + *len, src, static_cast<size_t>(n));
    *len = static_cast<uint16_t>(*len + n);
    return true;
}

// Fold into the slab. Keeps newlines. Emoji become the short tags, everything else
// without an ASCII fold becomes "[?]". Returns false if the cap was hit.
bool FoldInto(std::string_view text, bool* truncated)
{
    *truncated = false;
    s_slab->text_len = 0;
    const int cap = kTextCap - 4;
    size_t index = 0;
    while (index < text.size()) {
        uint32_t cp = 0;
        if (!Decode(text, &index, &cp) || cp == 0) {
            continue;
        }
        if (cp == '\n') {
            if (!AppendRaw(s_slab->text, &s_slab->text_len, cap, "\n", 1)) {
                *truncated = true;
                break;
            }
            continue;
        }
        if (cp == '\r') {
            continue;
        }
        if (IsEmoji(cp)) {
            const char* tag = EmojiTag(cp);
            if (tag == nullptr) {
                tag = "[?]";
            }
            const int n = static_cast<int>(std::strlen(tag));
            if (!AppendRaw(s_slab->text, &s_slab->text_len, cap, tag, n)) {
                *truncated = true;
                break;
            }
            bool zwj = false;
            while (index < text.size()) {
                const size_t saved = index;
                uint32_t next = 0;
                if (!Decode(text, &index, &next)) {
                    break;
                }
                if (next == 0x200D) {
                    zwj = true;
                    continue;
                }
                if (IsEmojiMod(next) || (zwj && IsEmoji(next))) {
                    zwj = false;
                    continue;
                }
                index = saved;
                break;
            }
            continue;
        }
        char folded[8] = {};
        const int n = FoldCodepoint(cp, folded, static_cast<int>(sizeof(folded)));
        if (n > 0) {
            if (!AppendRaw(s_slab->text, &s_slab->text_len, cap, folded, n)) {
                *truncated = true;
                break;
            }
            continue;
        }
        if (cp >= 128) {
            if (!AppendRaw(s_slab->text, &s_slab->text_len, cap, "[?]", 3)) {
                *truncated = true;
                break;
            }
        }
    }
    if (*truncated) {
        AppendRaw(s_slab->text, &s_slab->text_len, kTextCap, "...", 3);
    }
    return true;
}

// `floor` is the first run of the line being built. A wrapped word is contiguous
// with the previous line's run, so merging across that boundary would pull the
// whole paragraph back onto line one.
bool AddRun(uint16_t off, uint16_t len, uint8_t style, uint16_t floor)
{
    if (len == 0) {
        return true;
    }
    if (s_slab->run_count > floor) {
        Run& prev = s_slab->runs[s_slab->run_count - 1];
        if (prev.style == style && static_cast<uint16_t>(prev.off + prev.len) == off) {
            prev.len = static_cast<uint16_t>(prev.len + len);
            return true;
        }
    }
    if (s_slab->run_count >= kRunCap) {
        return false;
    }
    Run& run = s_slab->runs[s_slab->run_count++];
    run.off = off;
    run.len = len;
    run.style = style;
    return true;
}

bool AddLine(uint8_t kind, int advance, int text_dy, int indent, const char* marker, uint16_t run_start,
             uint16_t run_end)
{
    if (s_slab->line_count >= kLineCap) {
        return false;
    }
    if (advance < 1) {
        advance = 1;
    }
    if (advance > 255) {
        advance = 255;
    }
    Line& line = s_slab->lines[s_slab->line_count++];
    line.run_start = run_start;
    line.run_count = static_cast<uint8_t>(run_end - run_start > 255 ? 255 : run_end - run_start);
    line.kind = kind;
    line.advance = static_cast<uint8_t>(advance);
    line.text_dy = static_cast<uint8_t>(text_dy > 255 ? 255 : text_dy);
    line.indent = static_cast<uint8_t>(indent > 255 ? 255 : indent);
    line.marker[0] = line.marker[1] = line.marker[2] = line.marker[3] = '\0';
    if (marker != nullptr) {
        for (int c = 0; c < 3 && marker[c] != '\0'; ++c) {
            line.marker[c] = marker[c];
        }
    }
    s_slab->total_height += line.advance;
    if (kind != kKindBlank) {
        s_slab->saw_content = true;
    }
    return true;
}

int MeasureSpan(uint8_t style, uint16_t off, uint16_t len)
{
    if (len == 0) {
        return 0;
    }
    return MeasureText(RoleFor(style, s_slab->body_role),
                       std::string_view(s_slab->text + off, len));
}

bool EmitWrapped(const Run* slices, int slice_count, uint8_t kind, int indent, const char* marker,
                 int width)
{
    const int inner = width > indent ? width - indent : 0;
    const int body_h = LineHeight(s_slab->body_role) + s_slab->line_gap;
    const int head_h = LineHeight(design::TypographyRole::kHeadingH3);
    const bool heading = slice_count > 0 && slices[0].style == kHead;
    const int slot = heading ? head_h : body_h;
    uint16_t run_start = s_slab->run_count;
    int column = 0;
    bool first = true;
    bool any = false;

    auto close_line = [&]() -> bool {
        const int gap = (heading && first && s_slab->saw_content) ? kHeadingGap : 0;
        const int advance = slot + gap;
        uint8_t line_kind = kKindText;
        if (first) {
            line_kind = kind;
        } else if (kind == kKindQuote) {
            line_kind = kKindQuote;
        }
        const int line_indent = indent;
        const char* line_marker = first ? marker : nullptr;
        const uint16_t run_end = s_slab->run_count;
        if (!AddLine(line_kind, advance, gap, line_indent, line_marker, run_start, run_end)) {
            return false;
        }
        first = false;
        any = true;
        run_start = s_slab->run_count;
        column = 0;
        return true;
    };

    if (slice_count == 0) {
        return close_line();
    }

    for (int s = 0; s < slice_count; ++s) {
        const Run& slice = slices[s];
        uint16_t i = 0;
        while (i < slice.len) {
            if (s_slab->text[slice.off + i] == ' ') {
                if (column == 0) {
                    ++i;
                    continue;
                }
                const int space_w = MeasureSpan(slice.style, slice.off + i, 1);
                if (column + space_w > inner && column > 0) {
                    if (!close_line()) {
                        return false;
                    }
                    ++i;
                    continue;
                }
                if (!AddRun(static_cast<uint16_t>(slice.off + i), 1, slice.style, run_start)) {
                    return false;
                }
                column += space_w;
                ++i;
                continue;
            }
            uint16_t j = i;
            while (j < slice.len && s_slab->text[slice.off + j] != ' ') {
                ++j;
            }
            const uint16_t word_off = static_cast<uint16_t>(slice.off + i);
            const uint16_t word_len = static_cast<uint16_t>(j - i);
            const int word_w = MeasureSpan(slice.style, word_off, word_len);
            if (column > 0 && (inner <= 0 || column + word_w > inner)) {
                if (!close_line()) {
                    return false;
                }
            }
            // A word wider than the box breaks on a character boundary. Anything
            // that fits stays whole, including after a hanging indent.
            if (word_w > inner) {
                uint16_t pos = 0;
                while (pos < word_len) {
                    const int limit = column == 0 ? inner : inner - column;
                    uint16_t fit = pos;
                    int acc = 0;
                    if (limit > 0) {
                        while (fit < word_len) {
                            const int cw = MeasureSpan(slice.style,
                                                       static_cast<uint16_t>(word_off + fit), 1);
                            if (fit > pos && acc + cw > limit) {
                                break;
                            }
                            acc += cw;
                            ++fit;
                            if (acc >= limit) {
                                break;
                            }
                        }
                    }
                    if (fit == pos) {
                        fit = static_cast<uint16_t>(pos + 1);
                        acc = MeasureSpan(slice.style, static_cast<uint16_t>(word_off + pos), 1);
                    }
                    const uint16_t piece = static_cast<uint16_t>(fit - pos);
                    if (!AddRun(static_cast<uint16_t>(word_off + pos), piece, slice.style, run_start)) {
                        return false;
                    }
                    column += acc;
                    pos = fit;
                    if (pos < word_len && !close_line()) {
                        return false;
                    }
                }
            } else {
                if (!AddRun(word_off, word_len, slice.style, run_start)) {
                    return false;
                }
                column += word_w;
            }
            i = j;
        }
    }
    if (s_slab->run_count > run_start || !any) {
        if (!close_line()) {
            return false;
        }
    }
    return true;
}

void Trim(const char** start, int* len)
{
    const char* s = *start;
    int n = *len;
    while (n > 0 && (*s == ' ' || *s == '\t')) {
        ++s;
        --n;
    }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) {
        --n;
    }
    *start = s;
    *len = n;
}

bool IsRule(const char* s, int n)
{
    if (n < 3) {
        return false;
    }
    const char c = s[0];
    if (c != '-' && c != '*' && c != '_') {
        return false;
    }
    for (int i = 1; i < n; ++i) {
        if (s[i] != c) {
            return false;
        }
    }
    return true;
}

bool IsFence(const char* s, int n)
{
    if (n < 3 || s[0] != '`' || s[1] != '`' || s[2] != '`') {
        return false;
    }
    int i = 3;
    while (i < n && s[i] == '`') {
        ++i;
    }
    if (i < n && s[i] == ' ') {
        ++i;
    }
    while (i < n && s[i] != ' ') {
        ++i;
    }
    return i == n;
}

bool WholeBold(const char* s, int n, const char** inner, int* inner_len)
{
    if (n < 4) {
        return false;
    }
    const bool star = s[0] == '*' && s[1] == '*' && s[n - 2] == '*' && s[n - 1] == '*';
    const bool under = s[0] == '_' && s[1] == '_' && s[n - 2] == '_' && s[n - 1] == '_';
    if (!star && !under) {
        return false;
    }
    const char* body = s + 2;
    const int body_n = n - 4;
    if (body_n <= 0) {
        return false;
    }
    const char mark0 = star ? '*' : '_';
    for (int i = 0; i + 1 < body_n; ++i) {
        if (body[i] == mark0 && body[i + 1] == mark0) {
            return false;
        }
    }
    *inner = body;
    *inner_len = body_n;
    return true;
}

int ParseInline(const char* s, int n, uint16_t base, Run* slices, int cap, uint8_t force_style)
{
    int count = 0;
    int i = 0;
    auto emit = [&](int off, int len, uint8_t style) {
        if (len <= 0 || count >= cap) {
            return;
        }
        if (count > 0 && slices[count - 1].style == style &&
            slices[count - 1].off + slices[count - 1].len == static_cast<uint16_t>(base + off)) {
            slices[count - 1].len = static_cast<uint16_t>(slices[count - 1].len + len);
            return;
        }
        slices[count].off = static_cast<uint16_t>(base + off);
        slices[count].len = static_cast<uint16_t>(len);
        slices[count].style = force_style != 0xFF ? force_style : style;
        ++count;
    };
    while (i < n && count < cap) {
        if ((s[i] == '*' && i + 1 < n && s[i + 1] == '*') ||
            (s[i] == '_' && i + 1 < n && s[i + 1] == '_')) {
            const char a = s[i];
            const int close = [&]() {
                for (int k = i + 2; k + 1 < n; ++k) {
                    if (s[k] == a && s[k + 1] == a) {
                        return k;
                    }
                }
                return -1;
            }();
            if (close > i + 2) {
                emit(i + 2, close - (i + 2), kBold);
                i = close + 2;
                continue;
            }
        }
        if (s[i] == '`') {
            int close = -1;
            for (int k = i + 1; k < n; ++k) {
                if (s[k] == '`') {
                    close = k;
                    break;
                }
            }
            if (close > i) {
                emit(i + 1, close - (i + 1), kBody);
                i = close + 1;
                continue;
            }
        }
        if (s[i] == '[') {
            int label_end = -1;
            for (int k = i + 1; k < n; ++k) {
                if (s[k] == ']') {
                    label_end = k;
                    break;
                }
            }
            if (label_end > i + 1 && label_end + 1 < n && s[label_end + 1] == '(') {
                int url_end = -1;
                for (int k = label_end + 2; k < n; ++k) {
                    if (s[k] == ')') {
                        url_end = k;
                        break;
                    }
                }
                if (url_end > label_end + 2) {
                    emit(i + 1, label_end - (i + 1), kBody);
                    i = url_end + 1;
                    continue;
                }
            }
        }
        int j = i + 1;
        while (j < n) {
            const bool marker = (s[j] == '`' || s[j] == '[') ||
                                (s[j] == '*' && j + 1 < n && s[j + 1] == '*') ||
                                (s[j] == '_' && j + 1 < n && s[j + 1] == '_');
            if (marker) {
                break;
            }
            ++j;
        }
        emit(i, j - i, kBody);
        i = j;
    }
    return count;
}

bool ParseLines(int width)
{
    const char* text = s_slab->text;
    const int n = s_slab->text_len;
    int i = 0;
    while (i <= n) {
        int end = i;
        while (end < n && text[end] != '\n') {
            ++end;
        }
        const char* raw = text + i;
        int raw_n = end - i;
        const char* line = raw;
        int line_n = raw_n;
        Trim(&line, &line_n);
        const uint16_t base = static_cast<uint16_t>(line - text);
        const int body_h = LineHeight(s_slab->body_role) + s_slab->line_gap;

        if (line_n == 0) {
            if (!AddLine(kKindBlank, body_h, 0, 0, nullptr, s_slab->run_count, s_slab->run_count)) {
                return false;
            }
        } else if (IsFence(line, line_n)) {
            // Drop the fence. The lines under it stay plain.
        } else if (IsRule(line, line_n)) {
            if (!AddLine(kKindRule, kRuleAdvance, 0, 0, nullptr, s_slab->run_count, s_slab->run_count)) {
                return false;
            }
        } else {
            Run slices[kSliceCap] = {};
            int slice_count = 0;
            uint8_t kind = kKindText;
            int indent = 0;
            char marker[4] = {};
            const char* body = line;
            int body_n = line_n;
            uint16_t body_base = base;
            uint8_t force = 0xFF;

            if (line[0] == '>' && (line_n == 1 || line[1] == ' ')) {
                kind = kKindQuote;
                indent = kQuoteIndent;
                const int skip = line_n > 1 && line[1] == ' ' ? 2 : 1;
                body = line + skip;
                body_n = line_n - skip;
                body_base = static_cast<uint16_t>(base + skip);
            } else if ((line[0] == '-' || line[0] == '*' || line[0] == '+') && line_n > 1 &&
                       line[1] == ' ') {
                kind = kKindBullet;
                indent = kBulletIndent;
                body = line + 2;
                body_n = line_n - 2;
                body_base = static_cast<uint16_t>(base + 2);
            } else if (line_n > 2 && line[0] >= '0' && line[0] <= '9') {
                int digits = 0;
                while (digits < line_n && digits < 2 && line[digits] >= '0' && line[digits] <= '9') {
                    ++digits;
                }
                if (digits > 0 && digits < line_n && (line[digits] == '.' || line[digits] == ')') &&
                    digits + 1 < line_n && line[digits + 1] == ' ') {
                    kind = kKindNumber;
                    marker[0] = line[0];
                    if (digits == 2) {
                        marker[1] = line[1];
                        marker[2] = '.';
                    } else {
                        marker[1] = '.';
                    }
                    const int marker_w = MeasureText(s_slab->body_role, marker);
                    indent = marker_w + 10;
                    if (indent < 28) {
                        indent = 28;
                    }
                    const int skip = digits + 2;
                    body = line + skip;
                    body_n = line_n - skip;
                    body_base = static_cast<uint16_t>(base + skip);
                }
            }

            if (kind == kKindText) {
                int hashes = 0;
                while (hashes < line_n && hashes < 3 && line[hashes] == '#') {
                    ++hashes;
                }
                if (hashes > 0 && hashes < line_n && line[hashes] == ' ') {
                    force = kHead;
                    body = line + hashes + 1;
                    body_n = line_n - hashes - 1;
                    body_base = static_cast<uint16_t>(base + hashes + 1);
                } else {
                    const char* inner = nullptr;
                    int inner_n = 0;
                    if (WholeBold(line, line_n, &inner, &inner_n)) {
                        force = kHead;
                        body = inner;
                        body_n = inner_n;
                        body_base = static_cast<uint16_t>(inner - text);
                    }
                }
            }

            slice_count = ParseInline(body, body_n, body_base, slices, kSliceCap, force);
            if (!EmitWrapped(slices, slice_count, kind, indent, marker[0] != '\0' ? marker : nullptr,
                             width)) {
                return false;
            }
        }

        if (end >= n) {
            break;
        }
        i = end + 1;
    }
    return true;
}

}  // namespace

bool BuildMarkdown(std::string_view text, int max_width, design::TypographyRole body_role, int line_gap)
{
    if (!EnsureSlab()) {
        return false;
    }
    // The slab lives in PSRAM. Zero it in place; a Slab temporary would blow the display stack.
    std::memset(s_slab, 0, sizeof(Slab));
    s_slab->body_role = body_role;
    s_slab->line_gap = line_gap < 0 ? 0 : line_gap;
    if (max_width < 1) {
        max_width = 1;
    }
    bool truncated = false;
    FoldInto(text, &truncated);
    if (!ParseLines(max_width)) {
        // The slab filled. Keep what fit and mark the end.
        if (s_slab->text_len + 3 <= kTextCap) {
            std::memcpy(s_slab->text + s_slab->text_len, "...", 3);
            const uint16_t off = s_slab->text_len;
            s_slab->text_len = static_cast<uint16_t>(s_slab->text_len + 3);
            const uint16_t start = s_slab->run_count;
            if (AddRun(off, 3, kBody, start)) {
                const int h = LineHeight(s_slab->body_role) + s_slab->line_gap;
                AddLine(kKindText, h, 0, 0, nullptr, start, s_slab->run_count);
            }
        }
    }
    (void)truncated;
    return true;
}

int MarkdownLineCount()
{
    return s_slab == nullptr ? 0 : static_cast<int>(s_slab->line_count);
}

int MarkdownTotalHeight()
{
    return s_slab == nullptr ? 0 : s_slab->total_height;
}

int MarkdownLineAdvance(int index)
{
    if (s_slab == nullptr || index < 0 || index >= s_slab->line_count) {
        return 0;
    }
    return s_slab->lines[index].advance;
}

void DrawMarkdownLine(uint8_t* framebuffer,
                      int raw_width,
                      int raw_height,
                      int portrait_width,
                      int portrait_height,
                      int x,
                      int y,
                      int content_width,
                      int index,
                      uint8_t color)
{
    if (s_slab == nullptr || index < 0 || index >= s_slab->line_count) {
        return;
    }
    const Line& line = s_slab->lines[index];
    const int text_y = y + line.text_dy;
    if (line.kind == kKindRule) {
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                         {x, y + 8, content_width, 1}, color);
        return;
    }
    if (line.kind == kKindBullet) {
        const int disc = 6;
        const int cy = text_y + (LineHeight(s_slab->body_role) - disc) / 2;
        FillRoundedPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                                {x + 4, cy, disc, disc}, 3, color);
    }
    if (line.kind == kKindNumber && line.marker[0] != '\0') {
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height, x,
                           text_y, line.marker, s_slab->body_role, color);
    }
    if (line.kind == kKindQuote) {
        const int h = LineHeight(s_slab->body_role);
        FillPortraitRect(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                         {x, text_y + 4, 2, std::max(1, h - 8)}, color);
    }
    int cursor = x + line.indent;
    const uint16_t end = static_cast<uint16_t>(line.run_start + line.run_count);
    for (uint16_t r = line.run_start; r < end && r < s_slab->run_count; ++r) {
        const Run& run = s_slab->runs[r];
        const std::string_view span(s_slab->text + run.off, run.len);
        const auto role = RoleFor(run.style, s_slab->body_role);
        DrawTypographyText(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                           cursor, text_y, span, role, color);
        cursor += MeasureText(role, span);
    }
}

}  // namespace epaper_ui
