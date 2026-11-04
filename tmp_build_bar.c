/* Build one bar (container + track + fill + knob) at an absolute y.
 * Returns the container; the caller keeps track/fill/knob via out params. */
static lv_obj_t *_make_bar(lv_obj_t *parent, int y,
                           lv_obj_t **track, lv_obj_t **fill,
                           lv_obj_t **knob, lv_event_cb_t cb,
                           uint32_t fill_color)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, BAR_W, BAR_H);
    lv_obj_set_pos(bar, BAR_X, y);
    lv_obj_set_style_bg_color(bar, lv_color_hex(_UI_CAPSULE), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bar, BAR_H / 2, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(bar, cb, LV_EVENT_PRESS_LOST, NULL);

    /* track: the unfilled remainder, inset so the knob has room to travel */
    *track = lv_obj_create(bar);
    lv_obj_remove_style_all(*track);
    lv_obj_set_size(*track, BAR_W - BAR_KNOB_SZ, BAR_TRACK_H);
    lv_obj_set_pos(*track, BAR_KNOB_SZ / 2, (BAR_H - BAR_TRACK_H) / 2);
    lv_obj_set_style_bg_color(*track, lv_color_hex(_UI_TRACK), 0);
    lv_obj_set_style_bg_opa(*track, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*track, BAR_TRACK_H / 2, 0);
    lv_obj_set_style_border_width(*track, 0, 0);
    lv_obj_clear_flag(*track, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(*track, LV_OBJ_FLAG_CLICKABLE);

    /* fill: drawn on top of the track, width set from the current value */
    *fill = lv_obj_create(bar);
    lv_obj_remove_style_all(*fill);
    lv_obj_set_size(*fill, 0, BAR_TRACK_H);
    lv_obj_set_pos(*fill, BAR_KNOB_SZ / 2, (BAR_H - BAR_TRACK_H) / 2);
    lv_obj_set_style_bg_color(*fill, lv_color_hex(fill_color), 0);
    lv_obj_set_style_bg_opa(*fill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*fill, BAR_TRACK_H / 2, 0);
    lv_obj_set_style_border_width(*fill, 0, 0);
    lv_obj_clear_flag(*fill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(*fill, LV_OBJ_FLAG_CLICKABLE);

    /* knob */
    *knob = lv_obj_create(bar);
    lv_obj_remove_style_all(*knob);
    lv_obj_set_size(*knob, BAR_KNOB_SZ, BAR_KNOB_SZ);
    lv_obj_set_pos(*knob, 0, (BAR_H - BAR_KNOB_SZ) / 2);
    lv_obj_set_style_bg_color(*knob, lv_color_hex(fill_color), 0);
    lv_obj_set_style_bg_opa(*knob, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(*knob, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(*knob, 0, 0);
    lv_obj_clear_flag(*knob, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(*knob, LV_OBJ_FLAG_CLICKABLE);

    return bar;
}

/* Build a bar's value label at x=BAR_VAL_X, vertically centred on its bar. */
static lv_obj_t *_make_bar_label(lv_obj_t *parent, int y, int h)
{
    lv_obj_t *lbl = lv_label_create(parent);
    cos_label_set_font_size(lbl, COS_FONT_SIZE_TINY);
    lv_obj_set_style_text_color(lbl, lv_color_hex(_UI_DIM), 0);
    lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);
    lv_obj_set_width(lbl, BAR_VAL_W);
    lv_obj_set_pos(lbl, BAR_VAL_X, y + (h - 12) / 2);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(lbl, LV_OBJ_FLAG_SCROLLABLE);
    return lbl;
}

/* Two permanent bars, stacked above the action capsule:
 *   progress (blue) with "0:12/0:43" on the right
 *   rate     (amber) with "1.50x"     on the right
 * Having both visible at once removes the old mode switch entirely. */
static void _build_bar(lv_obj_t *parent)
{
    _make_bar(parent, BAR_PROG_Y, &s_pbar_track, &s_pbar_fill,
              &s_pbar_knob, _pbar_event_cb, _UI_ACCENT);
    s_pbar = lv_obj_get_parent(s_pbar_track);
    s_pbar_val = _make_bar_label(parent, BAR_PROG_Y, BAR_H);

    _make_bar(parent, BAR_RATE_Y, &s_rbar_track, &s_rbar_fill,
              &s_rbar_knob, _rbar_event_cb, _UI_STAR_ON);
    s_rbar = lv_obj_get_parent(s_rbar_track);
    s_rbar_val = _make_bar_label(parent, BAR_RATE_Y, BAR_H);
}

