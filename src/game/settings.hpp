/*
 * PoqHD's settings in the game's own settings panel (游戏设置, JM31).
 *
 * The panel gets a section of its own below its boxes (画面与增强): its
 * picture is made taller (hdart/settings_panel.py, DBF1DEC0_page.png), the
 * buttons under it move down, and its controls are the game's own kinds,
 * added to the panel's lines in DialogInfo.ini: text labels, ◀ value ▶
 * choosers like 光影效果, check boxes like 血腥开关. The game's 分辨率 chooser
 * shows PoqHD's sizes.
 *
 * The panel works as the game's own settings do: ◀ ▶ and the check boxes
 * change what the panel shows, 确定 applies it all, 取消 forgets it, 默认设置
 * sets the defaults. The panel's class is the game's: its data exchange, init
 * and message map (MFC-like) are extended through its vtable.
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace settings
{

/* the panel's geometry, 568 wide (hdart/settings_panel.py reads it) */
namespace panel
{

constexpr int section_y = 338;          /* the section begins here in the original panel (373 high) */
constexpr int section_rows = 286;       /* and makes it this much taller */
constexpr int title_y = 344;            /* the title strip, 14 rows */
constexpr int choice_x = 40;            /* choosers: the label, the value box below it */
constexpr int choice_y = 366;
constexpr int choice_dx = 262;
constexpr int choice_dy = 56;
constexpr int choice_cols = 2;
constexpr int choice_count = 5;         /* a last row not full: centred */
constexpr int box_dx = 26;              /* the value box (164x36, 光影效果's) from the chooser's place */
constexpr int box_dy = 18;
constexpr int toggle_x = 44;            /* check boxes: the emblem (22x22, 血腥开关's), its label right of it */
constexpr int toggle_y = 542;
constexpr int toggle_dx = 126;
constexpr int toggle_dy = 30;
constexpr int toggle_cols = 4;
constexpr int toggle_count = 7;

}

/* the panel's dialog in DialogInfo.ini */
inline constexpr std::string_view dialog = "JM31_";

void init();

/* PoqHD's controls for the panel (DialogInfo.ini's lines, UTF-8) */
std::vector<std::string> controls();

/* a control of the panel's in place of the game's with this name; nothing: the game's stays */
std::optional<std::string_view> replacement(std::string_view name);

}
