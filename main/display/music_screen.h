#ifndef MUSIC_SCREEN_H
#define MUSIC_SCREEN_H

#include <lvgl.h>
#include <stdint.h>
#include <string>
#include <vector>

#include <memory>

class LvglImage;

// 全屏音乐界面：封面 + 歌名/歌手 + 滚动歌词 + 进度 + 上一首/暂停/下一首。
// 全部操作都在 LVGL 任务里执行，数据通过 MusicPlayer::GetSnapshot() 轮询。
class MusicScreen {
public:
    MusicScreen() = default;
    ~MusicScreen();

    MusicScreen(const MusicScreen&) = delete;
    MusicScreen& operator=(const MusicScreen&) = delete;

    void Create(lv_obj_t* parent, const lv_font_t* text_font, const lv_font_t* icon_font);
    void Show();
    void Hide();
    bool IsShown() const;
    void Update();

private:
    static void OnPreviousClicked(lv_event_t* e);
    static void OnTogglePauseClicked(lv_event_t* e);
    static void OnNextClicked(lv_event_t* e);
    static void OnCloseClicked(lv_event_t* e);

    void SetCover(std::unique_ptr<LvglImage> cover);
    void RefreshLyricTexts();
    void RefreshLyricHighlight(bool force);

    lv_obj_t* root_ = nullptr;
    lv_obj_t* cover_box_ = nullptr;
    lv_obj_t* cover_placeholder_ = nullptr;
    lv_obj_t* cover_image_ = nullptr;
    lv_obj_t* title_label_ = nullptr;
    lv_obj_t* artist_label_ = nullptr;
    lv_obj_t* progress_bar_ = nullptr;
    lv_obj_t* time_label_ = nullptr;
    lv_obj_t* lyric_prev_ = nullptr;
    lv_obj_t* lyric_current_ = nullptr;
    lv_obj_t* lyric_next_ = nullptr;
    lv_obj_t* previous_button_ = nullptr;
    lv_obj_t* toggle_button_ = nullptr;
    lv_obj_t* toggle_label_ = nullptr;
    lv_obj_t* next_button_ = nullptr;

    std::unique_ptr<LvglImage> cover_;
    std::vector<int> lyric_times_;             // 每行歌词的时间（ms），与 lyric_texts_ 对应
    std::vector<std::string> lyric_texts_;
    uint32_t lyric_version_ = UINT32_MAX;
    int lyric_index_ = -1;
    bool paused_ = false;
    bool can_step_ = false;
    std::string title_;
    std::string artist_;
};

#endif  // MUSIC_SCREEN_H