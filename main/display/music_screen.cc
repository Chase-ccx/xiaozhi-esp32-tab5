#include "music_screen.h"

#include <cstdio>

#include "lvgl_image.h"
#include "music_player.h"

namespace {

constexpr uint32_t kBackground = 0x0d0d12;
constexpr uint32_t kPanel = 0x17171f;
constexpr uint32_t kAccent = 0x1ed760;
constexpr uint32_t kTextMain = 0xf2f4f8;
constexpr uint32_t kTextDim = 0x8a90a0;
constexpr uint32_t kTextFaint = 0x5c6270;

// 整屏是 720x1280 竖屏，所有坐标按这个尺寸摆
constexpr int kScreenWidth = 720;
constexpr int kContentWidth = 600;

void CenteredLabel(lv_obj_t* label) {
    lv_obj_set_width(label, kContentWidth);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
}

void FormatTime(uint32_t ms, char* out, size_t out_size) {
    const uint32_t total_seconds = ms / 1000;
    snprintf(out, out_size, "%u:%02u", static_cast<unsigned>(total_seconds / 60),
             static_cast<unsigned>(total_seconds % 60));
}

}  // namespace

MusicScreen::~MusicScreen() {
    // 根对象挂在 lv_layer_top 上，随 display 一起销毁；这里只放开引用。
    cover_.reset();
    root_ = nullptr;
    cover_box_ = nullptr;
    cover_placeholder_ = nullptr;
    cover_image_ = nullptr;
    title_label_ = nullptr;
    artist_label_ = nullptr;
    progress_bar_ = nullptr;
    time_label_ = nullptr;
    lyric_prev_ = nullptr;
    lyric_current_ = nullptr;
    lyric_next_ = nullptr;
    previous_button_ = nullptr;
    toggle_button_ = nullptr;
    toggle_label_ = nullptr;
    next_button_ = nullptr;
}

void MusicScreen::Create(lv_obj_t* parent, const lv_font_t* text_font, const lv_font_t* icon_font) {
    if (root_ != nullptr || parent == nullptr) {
        return;
    }

    root_ = lv_obj_create(parent);
    lv_obj_set_size(root_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(root_, lv_color_hex(kBackground), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root_, 0, 0);
    lv_obj_set_style_radius(root_, 0, 0);
    lv_obj_set_style_pad_all(root_, 0, 0);
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);

    // 封面
    cover_box_ = lv_obj_create(root_);
    lv_obj_set_size(cover_box_, 360, 360);
    lv_obj_set_pos(cover_box_, (kScreenWidth - 360) / 2, 110);
    lv_obj_set_style_bg_color(cover_box_, lv_color_hex(kPanel), 0);
    lv_obj_set_style_bg_opa(cover_box_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cover_box_, 0, 0);
    lv_obj_set_style_radius(cover_box_, 20, 0);
    lv_obj_set_style_pad_all(cover_box_, 0, 0);
    lv_obj_remove_flag(cover_box_, LV_OBJ_FLAG_SCROLLABLE);

    cover_placeholder_ = lv_label_create(cover_box_);
    lv_label_set_text(cover_placeholder_, icon_font != nullptr ? LV_SYMBOL_AUDIO : "♪");
    if (icon_font != nullptr) {
        lv_obj_set_style_text_font(cover_placeholder_, icon_font, 0);
    }
    lv_obj_set_style_text_color(cover_placeholder_, lv_color_hex(kTextFaint), 0);
    lv_obj_center(cover_placeholder_);

    // 歌名 / 歌手
    title_label_ = lv_label_create(root_);
    lv_label_set_text(title_label_, "");
    lv_obj_set_pos(title_label_, (kScreenWidth - kContentWidth) / 2, 500);
    lv_label_set_long_mode(title_label_, LV_LABEL_LONG_CLIP);
    CenteredLabel(title_label_);
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(title_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(title_label_, lv_color_hex(kTextMain), 0);

    artist_label_ = lv_label_create(root_);
    lv_label_set_text(artist_label_, "");
    lv_obj_set_pos(artist_label_, (kScreenWidth - kContentWidth) / 2, 548);
    lv_label_set_long_mode(artist_label_, LV_LABEL_LONG_CLIP);
    CenteredLabel(artist_label_);
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(artist_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(artist_label_, lv_color_hex(kTextDim), 0);

    // 进度条
    progress_bar_ = lv_bar_create(root_);
    lv_obj_set_size(progress_bar_, kContentWidth, 8);
    lv_obj_set_pos(progress_bar_, (kScreenWidth - kContentWidth) / 2, 596);
    lv_obj_set_style_radius(progress_bar_, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(progress_bar_, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(progress_bar_, lv_color_hex(0x2a2a36), LV_PART_MAIN);
    lv_obj_set_style_bg_color(progress_bar_, lv_color_hex(kAccent), LV_PART_INDICATOR);
    lv_bar_set_range(progress_bar_, 0, 1000);
    lv_bar_set_value(progress_bar_, 0, LV_ANIM_OFF);

    time_label_ = lv_label_create(root_);
    lv_label_set_text(time_label_, "0:00 / 0:00");
    lv_obj_set_pos(time_label_, (kScreenWidth - kContentWidth) / 2, 616);
    CenteredLabel(time_label_);
    if (text_font != nullptr) {
        lv_obj_set_style_text_font(time_label_, text_font, 0);
    }
    lv_obj_set_style_text_color(time_label_, lv_color_hex(kTextFaint), 0);

    // 歌词三行
    const struct {
        lv_obj_t** label;
        int y;
        uint32_t color;
    } lyric_rows[] = {
        {&lyric_prev_, 690, kTextFaint},
        {&lyric_current_, 746, kTextMain},
        {&lyric_next_, 802, kTextFaint},
    };
    for (const auto& row : lyric_rows) {
        lv_obj_t* label = lv_label_create(root_);
        lv_label_set_text(label, "");
        lv_obj_set_pos(label, (kScreenWidth - kContentWidth) / 2, row.y);
        lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
        CenteredLabel(label);
        if (text_font != nullptr) {
            lv_obj_set_style_text_font(label, text_font, 0);
        }
        lv_obj_set_style_text_color(label, lv_color_hex(row.color), 0);
        *row.label = label;
    }

    // 上一首 / 暂停 / 下一首
    previous_button_ = lv_button_create(root_);
    lv_obj_set_size(previous_button_, 76, 76);
    lv_obj_set_pos(previous_button_, 162, 1090);
    lv_obj_set_style_radius(previous_button_, 38, 0);
    lv_obj_set_style_bg_color(previous_button_, lv_color_hex(kPanel), 0);
    lv_obj_set_style_border_width(previous_button_, 0, 0);
    lv_obj_add_event_cb(previous_button_, OnPreviousClicked, LV_EVENT_CLICKED, this);
    {
        lv_obj_t* symbol = lv_label_create(previous_button_);
        lv_label_set_text(symbol, LV_SYMBOL_PREV);
        if (icon_font != nullptr) {
            lv_obj_set_style_text_font(symbol, icon_font, 0);
        }
        lv_obj_set_style_text_color(symbol, lv_color_hex(kTextMain), 0);
        lv_obj_center(symbol);
    }

    toggle_button_ = lv_button_create(root_);
    lv_obj_set_size(toggle_button_, 88, 88);
    lv_obj_set_pos(toggle_button_, 316, 1084);
    lv_obj_set_style_radius(toggle_button_, 44, 0);
    lv_obj_set_style_bg_color(toggle_button_, lv_color_hex(kAccent), 0);
    lv_obj_set_style_border_width(toggle_button_, 0, 0);
    lv_obj_add_event_cb(toggle_button_, OnTogglePauseClicked, LV_EVENT_CLICKED, this);
    toggle_label_ = lv_label_create(toggle_button_);
    lv_label_set_text(toggle_label_, LV_SYMBOL_PAUSE);
    if (icon_font != nullptr) {
        lv_obj_set_style_text_font(toggle_label_, icon_font, 0);
    }
    lv_obj_set_style_text_color(toggle_label_, lv_color_hex(0x07130a), 0);
    lv_obj_center(toggle_label_);

    next_button_ = lv_button_create(root_);
    lv_obj_set_size(next_button_, 76, 76);
    lv_obj_set_pos(next_button_, 482, 1090);
    lv_obj_set_style_radius(next_button_, 38, 0);
    lv_obj_set_style_bg_color(next_button_, lv_color_hex(kPanel), 0);
    lv_obj_set_style_border_width(next_button_, 0, 0);
    lv_obj_add_event_cb(next_button_, OnNextClicked, LV_EVENT_CLICKED, this);
    {
        lv_obj_t* symbol = lv_label_create(next_button_);
        lv_label_set_text(symbol, LV_SYMBOL_NEXT);
        if (icon_font != nullptr) {
            lv_obj_set_style_text_font(symbol, icon_font, 0);
        }
        lv_obj_set_style_text_color(symbol, lv_color_hex(kTextMain), 0);
        lv_obj_center(symbol);
    }

    // 右上角关闭：停止播放，回到对话界面
    lv_obj_t* close_button = lv_button_create(root_);
    lv_obj_set_size(close_button, 64, 64);
    lv_obj_set_pos(close_button, 600, 40);
    lv_obj_set_style_radius(close_button, 32, 0);
    lv_obj_set_style_bg_color(close_button, lv_color_hex(kPanel), 0);
    lv_obj_set_style_border_width(close_button, 0, 0);
    lv_obj_add_event_cb(close_button, OnCloseClicked, LV_EVENT_CLICKED, this);
    {
        lv_obj_t* symbol = lv_label_create(close_button);
        lv_label_set_text(symbol, LV_SYMBOL_CLOSE);
        if (icon_font != nullptr) {
            lv_obj_set_style_text_font(symbol, icon_font, 0);
        }
        lv_obj_set_style_text_color(symbol, lv_color_hex(kTextDim), 0);
        lv_obj_center(symbol);
    }

    lyric_texts_.clear();
    lyric_times_.clear();
    lyric_version_ = UINT32_MAX;
    lyric_index_ = -1;
}

bool MusicScreen::IsShown() const {
    return root_ != nullptr && !lv_obj_has_flag(root_, LV_OBJ_FLAG_HIDDEN);
}

void MusicScreen::Show() {
    if (root_ == nullptr || IsShown()) {
        return;
    }
    lv_obj_remove_flag(root_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(root_);
}

void MusicScreen::Hide() {
    if (root_ == nullptr || !IsShown()) {
        return;
    }
    lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
}

void MusicScreen::SetCover(std::unique_ptr<LvglImage> cover) {
    if (cover == nullptr || cover->image_dsc() == nullptr) {
        return;
    }
    if (cover_image_ == nullptr) {
        cover_image_ = lv_image_create(cover_box_);
        lv_obj_center(cover_image_);
        lv_obj_set_style_radius(cover_image_, 20, 0);
        lv_obj_set_style_clip_corner(cover_image_, true, 0);
    }
    // 先挂新图再释放旧图：LVGL 绘图时才读指针，当前就在 LVGL 任务里，不会撞。
    lv_image_set_src(cover_image_, cover->image_dsc());
    lv_obj_add_flag(cover_placeholder_, LV_OBJ_FLAG_HIDDEN);
    cover_ = std::move(cover);
}

void MusicScreen::RefreshLyricTexts() {
    lyric_index_ = -1;
    lv_label_set_text(lyric_prev_, "");
    lv_label_set_text(lyric_current_, "");
    lv_label_set_text(lyric_next_, "");
}

void MusicScreen::RefreshLyricHighlight(bool force) {
    (void)force;
    if (lyric_texts_.empty()) {
        lv_label_set_text(lyric_prev_, "");
        lv_label_set_text(lyric_current_, "");
        lv_label_set_text(lyric_next_, "");
        return;
    }
    const int index = lyric_index_ < 0 ? 0 : lyric_index_;
    lyric_index_ = index;
    lv_label_set_text(lyric_prev_, index > 0 ? lyric_texts_[index - 1].c_str() : "");
    lv_label_set_text(lyric_current_, lyric_texts_[index].c_str());
    lv_label_set_text(lyric_next_, index + 1 < static_cast<int>(lyric_texts_.size())
                                        ? lyric_texts_[index + 1].c_str()
                                        : "");
}

void MusicScreen::Update() {
    auto& player = MusicPlayer::GetInstance();
    const auto snapshot = player.GetSnapshot();

    if (auto cover = player.TakeCover(); cover != nullptr) {
        SetCover(std::move(cover));
    }

    if (snapshot.title != title_) {
        title_ = snapshot.title;
        lv_label_set_text(title_label_, title_.c_str());
    }
    if (snapshot.artist != artist_) {
        artist_ = snapshot.artist;
        lv_label_set_text(artist_label_, artist_.empty() ? "未知歌手" : artist_.c_str());
    }

    if (snapshot.duration_ms > 0) {
        lv_bar_set_range(progress_bar_, 0, static_cast<int32_t>(snapshot.duration_ms));
        lv_bar_set_value(progress_bar_, static_cast<int32_t>(snapshot.position_ms), LV_ANIM_OFF);
    } else {
        lv_bar_set_range(progress_bar_, 0, 1000);
        lv_bar_set_value(progress_bar_, 0, LV_ANIM_OFF);
    }
    char elapsed[16];
    char total[16];
    FormatTime(snapshot.position_ms, elapsed, sizeof(elapsed));
    FormatTime(snapshot.duration_ms, total, sizeof(total));
    lv_label_set_text_fmt(time_label_, "%s / %s", elapsed, total);

    if (snapshot.paused != paused_) {
        paused_ = snapshot.paused;
        lv_label_set_text(toggle_label_, paused_ ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    }
    if (snapshot.can_next != can_step_) {
        can_step_ = snapshot.can_next;
        lv_obj_set_style_bg_opa(previous_button_, can_step_ ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_set_style_bg_opa(next_button_, can_step_ ? LV_OPA_COVER : LV_OPA_30, 0);
    }

    if (snapshot.lyric_version != lyric_version_) {
        lyric_version_ = snapshot.lyric_version;
        const auto lines = player.GetLyricLines();
        lyric_times_.clear();
        lyric_texts_.clear();
        lyric_times_.reserve(lines.size());
        lyric_texts_.reserve(lines.size());
        for (const auto& line : lines) {
            lyric_times_.push_back(line.time_ms);
            lyric_texts_.push_back(line.text);
        }
        RefreshLyricTexts();
    }

    if (!lyric_times_.empty()) {
        const int position = static_cast<int>(snapshot.position_ms);
        int index = lyric_index_ < 0 ? 0 : lyric_index_;
        while (index + 1 < static_cast<int>(lyric_times_.size()) &&
               lyric_times_[index + 1] <= position) {
            ++index;
        }
        while (index > 0 && lyric_times_[index] > position) {
            --index;
        }
        if (index != lyric_index_) {
            lyric_index_ = index;
            RefreshLyricHighlight(false);
        }
    }
}

void MusicScreen::OnPreviousClicked(lv_event_t* e) {
    auto* screen = static_cast<MusicScreen*>(lv_event_get_user_data(e));
    if (screen != nullptr) {
        MusicPlayer::GetInstance().Previous();
    }
}

void MusicScreen::OnTogglePauseClicked(lv_event_t* e) {
    auto* screen = static_cast<MusicScreen*>(lv_event_get_user_data(e));
    if (screen != nullptr) {
        MusicPlayer::GetInstance().TogglePause();
    }
}

void MusicScreen::OnNextClicked(lv_event_t* e) {
    auto* screen = static_cast<MusicScreen*>(lv_event_get_user_data(e));
    if (screen != nullptr) {
        MusicPlayer::GetInstance().Next();
    }
}

void MusicScreen::OnCloseClicked(lv_event_t* e) {
    auto* screen = static_cast<MusicScreen*>(lv_event_get_user_data(e));
    if (screen != nullptr) {
        MusicPlayer::GetInstance().Stop();
    }
}