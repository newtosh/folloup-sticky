#ifndef EPAPER_UI_MARKDOWN_TEXT_H_
#define EPAPER_UI_MARKDOWN_TEXT_H_

#include <cstdint>
#include <string_view>

#include "design_tokens.h"

namespace epaper_ui {

// One reused PSRAM slab. Built and drawn on the display task only.
// A false return means the slab could not be allocated; the caller draws plain text.
bool BuildMarkdown(std::string_view text, int max_width, design::TypographyRole body_role, int line_gap);

int MarkdownLineCount();
int MarkdownTotalHeight();

void DrawMarkdownLine(uint8_t* framebuffer,
                      int raw_width,
                      int raw_height,
                      int portrait_width,
                      int portrait_height,
                      int x,
                      int y,
                      int content_width,
                      int index,
                      uint8_t color);

int MarkdownLineAdvance(int index);

}  // namespace epaper_ui

#endif  // EPAPER_UI_MARKDOWN_TEXT_H_
