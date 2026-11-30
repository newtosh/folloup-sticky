#include "epaper_ui/page_title.h"

#include "epaper_ui/button_icon.h"
#include "epaper_ui/font_renderer.h"
#include "project_assets.h"
#include "render_utils.h"

namespace epaper_ui {

int DrawPageTitle(uint8_t* framebuffer,
                  int raw_width,
                  int raw_height,
                  int portrait_width,
                  int portrait_height,
                  int x,
                  int y,
                  std::string_view title,
                  bool show_back,
                  bool back_selected)
{
    constexpr auto kTitleRole = design::TypographyRole::kHeadingH1;
    const int line_height = LineHeight(kTitleRole);
    int title_x = x;
    if (show_back) {
        const ButtonIconStyle style = {};
        const ButtonIconState state = {
            .asset = project_assets::GetIcon(EmbeddedIconId::kChevronLeft),
            .selected = back_selected,
        };
        DrawButtonIcon(framebuffer,
                       raw_width,
                       raw_height,
                       portrait_width,
                       portrait_height,
                       x,
                       y + (line_height - style.size) / 2,
                       state,
                       style);
        title_x += style.size + design::spacing::k8;
    }
    DrawTypographyText(framebuffer,
                       raw_width,
                       raw_height,
                       portrait_width,
                       portrait_height,
                       title_x,
                       y,
                       title,
                       kTitleRole,
                       design::color::kBlack);
    return y + line_height;
}

}  // namespace epaper_ui
