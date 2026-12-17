#ifndef MAGICACTION5_UI_INTERNAL_H
#define MAGICACTION5_UI_INTERNAL_H

#include "magicaction5.h"
#include <stddef.h>

/* Embedded Wizard bindings shared by modules in the fingerprinted GUI process. */
typedef struct {
    void *group_class,*rectangle_class,*text_class,*item_class,*touch_class;
    void *settings_class,*control_class,*font_class,*font_resource,*font_zh_resource,*wrapper_class,*app_class,*liveview_class;
    void *front_page_class,*front_param_icon_class,*shadow_text_class;
    void (*shadow_string)(void *,void *);
    void (*shadow_size)(void *,int32_t),(*shadow_offset)(void *,int32_t);
    void (*shadow_color)(void *,uint32_t),(*shadow_align)(void *,uint32_t);
    void (*group_opacity)(void *,int32_t);
    void *(*new_object)(void *,void *);
    void *(*cast)(void *,void *);
    void *(*new_string)(const char *,int32_t);
    void *(*load_resource)(void *,void *);
    void (*lock)(void *);
    void (*unlock)(void *);
    uint32_t (*ticks)(void);
    void (*bounds)(void *,AcRect);
    void (*add)(void *,void *,int32_t);
    void (*add_behind)(void *,void *,void *);
    void (*attach_observer)(AcSlot,void *,int32_t);
    void (*detach_observer)(AcSlot,void *);
    void (*remove)(void *,void *);
    void *(*next_view)(void *,void *,uint32_t);
    void (*embedded)(void *,int32_t);
    void (*text_string)(void *,void *);
    void (*text_font)(void *,void *);
    void (*text_color)(void *,uint32_t);
    void (*text_alignment)(void *,uint32_t);
    void (*rectangle_color)(void *,uint32_t);
    void (*item_string)(void *,void *);
    void (*item_heading)(void *,void *);
    void (*item_foot)(void *,void *);
    void (*item_icon)(void *,void *);
    void (*item_font)(void *,void *);
    void (*item_prior_font)(void *,void *);
    void (*item_options)(void *,uint32_t);
    void (*item_state)(void *,uint32_t);
    void (*item_disable)(void *,int32_t);
    void (*item_count)(void *,int32_t);
    void (*item_number)(void *,int32_t);
    void (*item_press)(void *,AcSlot);
    void (*item_disabled_press)(void *,AcSlot);
    void (*list_count)(void *,int32_t);
    void (*list_refresh)(void *,void *);
    void (*list_scroll)(void *,int32_t);
    void *(*list_item)(void *,int32_t);
    void (*native_load)(void *,void *);
    void (*open_settings)(void *,void *);
    void (*native_snapshot)(void *,void *);
    uint8_t (*is_normal_photo)(void *),(*is_normal_video)(void *);
    void *pannel_class,*dtbtn_class,*aod_class,*adv_text_class,*outline_class,*param_tail_class;
    void (*param_native_outline_changed)(void *,void *);
    void (*group_visible)(void *,int32_t);
    void (*pannel_show)(void *);
    void *image_setting_page_class;
    void (*image_setting_back)(void *,void *);
    int32_t (*touch_hit)(void *,int32_t,int32_t,AcPoint);
    int32_t (*touch_move)(void *,int32_t,AcPoint);
    void (*touch_point[4])(void *,AcPoint);
    void (*touch_retarget)(void *,int32_t);
} EwApi;


extern EwApi ew;
extern int front_display;

typedef struct {
    void *metadata_auto,*metadata_class;
    void *(*auto_object)(void *,void *);
    void (*update)(void *);
    void (*label)(void *,void *);
    int ready;
} EwParameterApi;
extern EwParameterApi parameter_ew;

enum {
    OPTION_COMMAND=0x60, DTBTN_CHOICE=0x170, ADV_TEXT_FORMAT_STRING=0x4b8,
    PARAM_OUTLINE=0x8f0, PARAM_TAIL=0x1020, PARAM_NATIVE_BTNS=0x1f0, PARAM_NATIVE_COUNT=0x2468,
    VIEW_FRONT=0x20, VIEW_BEHIND=0x28, VIEW_FLAGS=0x40, VIEW_PARENT=0x30, VIEW_BOUNDS=0x50,
    FLAG_VISIBLE=0x1, FLAG_OUTLINE=0x200, FLAG_EMBEDDED=0x400,
    TOUCH_LEAVE_SLOT=0x80, TOUCH_ENTER_SLOT=0x90, TOUCH_RELEASE_SLOT=0xb0,
    TOUCH_PRESS_SLOT=0xc0, TOUCH_HIT_POS=0xf0, TOUCH_CURRENT_POS=0xf8,
    TOUCH_RETARGET_CONDITION=0x108, TOUCH_DIRECT_EVENTS=0x118,
    TOUCH_INSIDE=0x11a, TOUCH_AUTO_DEFLECTED=0x11b,
    PARAM_RETARGET=20, PARAM_RETARGET_DIRECTIONS=0x0f,
    DTBTN_BACKGROUND=0x1d0, DTBTN_TITLE=0x5a8, DTBTN_VALUE=0xaa0,
    ROUND_RADIUS=0x3b8, ADV_TEXT_ALIGN=0x4e0, ADV_TEXT_SIZE=0x4e4,
    ADV_TEXT_COLOR=0x4e8, ADV_TEXT_GAP=0x4f0
};

void *pointer_at(void *object,size_t offset);
int32_t int_at(void *object,size_t offset);
AcRect bounds_of(void *object);
void *string(const char *text);
int is_normal_photo(void);
int is_normal_video(void);
int fps_video_profile(void);
int touch_tap(const unsigned char *touch);
void *find_group(void *group,void *type,int depth,int *budget);
void *find(void *type);

void prepare_param_style(void);
void prepare_interval_settings(void);
int interval_settings_ready(void);
int open_interval_settings(void *panel);
void inspect_interval_cards(void *p,int photo,int video,int32_t *changed);
void drop_param_cards(int restore_position);
void refresh_param_interval(int32_t *changed);
void refresh_param_toggle(int32_t *changed);
void update_capture_badge(void *liveview,int32_t *changed);
void hook_shutter(void *page);
void *interval_debug_panel(void);
void interval_debug_scan(int alive);
void hide_panel(void);
void interval_debug_tick(int command,int *dump_pending,int32_t *changed);

void prepare_thermal_gauge(void);
void update_thermal_gauge(void *liveview,int32_t *changed);
void prepare_encoding_menu(void);
void inspect_encoding_menu(void *page);
void prepare_photo_format(void);
void inspect_photo_format(void *p,int visible,int32_t *changed);
void disarm_raw_format(void);
void unhook_format_button(void);

void prepare_video_color_list(void);
void update_video_color_option(void *root,int32_t *changed);
void update_video_color_card(void *panel,int32_t *changed);

#endif
