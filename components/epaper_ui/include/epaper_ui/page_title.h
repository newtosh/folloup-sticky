#ifndef EPAPER_UI_PAGE_TITLE_H_
#define EPAPER_UI_PAGE_TITLE_H_

#include <cstdint>
#include <string_view>

namespace epaper_ui {

// H1 page title at (x, y). Sub-pages show a back chevron button before the title (inverted when
// focused); the title text then starts to the right of it. Returns the title's bottom y.
int DrawPageTitle(uint8_t* framebuffer,
                  int raw_width,
                  int raw_height,
                  int portrait_width,
                  int portrait_height,
                  int x,
                  int y,
                  std::string_view title,
                  bool show_back,
                  bool back_selected);

}  // namespace epaper_ui

#endif  // EPAPER_UI_PAGE_TITLE_H_
