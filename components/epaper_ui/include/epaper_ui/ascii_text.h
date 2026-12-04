#ifndef EPAPER_UI_ASCII_TEXT_H_
#define EPAPER_UI_ASCII_TEXT_H_

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace epaper_ui {

// The e-paper fonts only contain ASCII 32-126. This walks a UTF-8 string and
// yields the ASCII the panel can draw: punctuation becomes ASCII, Latin accents
// lose their marks, and anything else (emoji, unsupported scripts) is dropped.
struct AsciiCursor {
    const char* data = nullptr;
    size_t size = 0;
    size_t index = 0;
    char pending[8] = {};
    uint8_t pending_len = 0;
    uint8_t pending_pos = 0;
};

void AsciiCursorInit(AsciiCursor* cursor, std::string_view text);
bool AsciiCursorNext(AsciiCursor* cursor, char* out);

// Fold one Unicode scalar to the ASCII AsciiCursor already draws.
// Returns the number of bytes written, or 0 when the codepoint is dropped.
// A newline is a space here; the markdown walker keeps real newlines itself.
int FoldCodepoint(uint32_t cp, char* out, int cap);

}  // namespace epaper_ui

#endif  // EPAPER_UI_ASCII_TEXT_H_
