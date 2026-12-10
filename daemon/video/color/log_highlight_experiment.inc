/* Archived AC204 experiment. Keep this code until a complete trial shows
 * that the path has no use. See docs/findings/log-highlights.md. */

typedef bool (*highlight_setting_fn)(const void *, void *, const void *, void *, void *);

static iq_execute_fn original_wb_execute, original_cs_execute, calculate_cs;
static highlight_setting_fn original_wb_setting, original_cs_setting;
static cc_commands_fn original_cs_commands;
static uintptr_t cs_hw_vtable;
static _Thread_local bool recording_wb;
static _Thread_local int cs_color;
static struct {
    struct gamma_table log, sdr;
} highlight_gamma[ML_COLOR_CLOG2];

static int wb_execute(void *object, void *input)
{
    static const char realtime_ife[] = "DjiCommonRealtimeEISPreview_IFE0_cam0";
    const char *label = pointer_at(object, 0xc0);
    bool previous = recording_wb;
    recording_wb = label && !strcmp(label, realtime_ife);
    int result = original_wb_execute(object, input);
    recording_wb = previous;
    return result;
}

/* Reduce the three WB211 Q10 gains together before the IFE loses headroom. */
static bool wb_setting(const void *input, void *region, const void *reserve, void *enable, void *output)
{
    bool result = original_wb_setting(input, region, reserve, enable, output);
    if (!result || !output || !recording_wb || !ml_active_video_color())
        return result;

    uint16_t gains[3];
    unsigned char *fields = (unsigned char *)output + 4;
    memcpy(gains, fields, sizeof(gains));
    for (size_t i = 0; i < ARRAY_LEN(gains); ++i)
        if (gains[i] < 2 || gains[i] > 32767)
            return result;
    for (size_t i = 0; i < ARRAY_LEN(gains); ++i)
        gains[i] = (gains[i] + 1u) / 2u;
    memcpy(fields, gains, sizeof(gains));
    return result;
}

static bool cs_setting(const void *input, void *region, const void *reserve, void *enable, void *output)
{
    if (!cs_color || !region || !reserve || !enable || !output)
        return original_cs_setting(input, region, reserve, enable, output);

    /* CS201 interpolates two chroma thresholds at the native luma knees.
     * This is the narrow trial. A bright colored surface can still lose chroma. */
    static const float knees[] = {
        0.f, 24.f, 48.f, 72.f, 96.f, 120.f, 144.f, 168.f,
        188.f, 194.f, 197.f, 199.f, 201.f, 203.f, 207.f, 255.f,
    };
    float shape[4][ARRAY_LEN(knees)];
    uint32_t active[2];
    const float shift = cs_color == ML_COLOR_DLOG ? 2.5f : 0.f;
    memcpy(shape, region, sizeof(shape));
    memcpy(active, enable, sizeof(active));
    memcpy(shape[0], knees, sizeof(knees));
    active[1] = 1;
    for (size_t i = 0; i < ARRAY_LEN(knees); ++i) {
        float t = fminf(1.f, fmaxf(0.f, (knees[i] + shift - 199.f) / 6.f));
        float weight = t * t * (3.f - 2.f * t);
        shape[2][i] += 12.f * weight;
        shape[3][i] += 17.f * weight;
    }
    return original_cs_setting(input, shape, reserve, active, output);
}

static int cs_execute(void *object, void *input)
{
    int result = original_cs_execute(object, input);
    if (result || !is_recording_pass(object, 0x188, input))
        return result;
    int color = ml_active_video_color();
    if (!color)
        return result;

    unsigned char *iq = pointer_at(input, 0x1040);
    void *hw = pointer_at(object, 0x8);
    void *buffers = pointer_at(input, 0x1058);
    if (!iq || !hw || (uintptr_t)pointer_at(hw, 0) != cs_hw_vtable ||
        !pointer_at(hw, 0x30) || !pointer_at(object, 0x198) ||
        !pointer_at(object, 0x1a0) || !buffers || !pointer_at(buffers, 0x20))
        return result;

    uint32_t enabled;
    memcpy(&enabled, iq + 0xcc4, sizeof(enabled));
    if (enabled)
        return result;

    int previous = cs_color;
    cs_color = color;
    int calculation = calculate_cs(object, input);
    cs_color = previous;
    if (!calculation && !original_cs_commands(hw, input, NULL)) {
        enabled = 1;
        memcpy(iq + 0xcc4, &enabled, sizeof(enabled));
    }
    return result;
}

static bool install_highlight_experiment(uintptr_t base)
{
    enum {
        WB_EXECUTE_SLOT = 0x1e20e60, WB_EXECUTE = 0xeb9470,
        WB_SETTING_SLOT = 0x1e5c6b0, WB_SETTING = 0x1347250,
        CS_EXECUTE_SLOT = 0x1e21a68, CS_EXECUTE = 0xee36f0,
        CS_SETTING_SLOT = 0x1e5c600, CS_SETTING = 0x131dab0,
        CS_CALCULATE = 0xee31a0, CS_COMMANDS = 0x124c000, CS_VTABLE = 0x1e4b498,
    };
    uintptr_t *wb_execute_slot = (uintptr_t *)(base + WB_EXECUTE_SLOT);
    uintptr_t *wb_setting_slot = (uintptr_t *)(base + WB_SETTING_SLOT);
    uintptr_t *cs_execute_slot = (uintptr_t *)(base + CS_EXECUTE_SLOT);
    uintptr_t *cs_setting_slot = (uintptr_t *)(base + CS_SETTING_SLOT);
    cs_hw_vtable = base + CS_VTABLE + 16;
    if (*wb_execute_slot != base + WB_EXECUTE || *wb_setting_slot != base + WB_SETTING ||
        *cs_execute_slot != base + CS_EXECUTE || *cs_setting_slot != base + CS_SETTING ||
        *(const uintptr_t *)cs_hw_vtable != base + CS_COMMANDS)
        return false;

    void *wb_page = (void *)((uintptr_t)wb_execute_slot & ~(uintptr_t)4095);
    void *cs_page = (void *)((uintptr_t)cs_execute_slot & ~(uintptr_t)4095);
    if (mprotect(wb_page, 4096, PROT_READ | PROT_WRITE))
        return false;
    if (mprotect(cs_page, 4096, PROT_READ | PROT_WRITE)) {
        mprotect(wb_page, 4096, PROT_READ);
        return false;
    }

    original_wb_execute = (iq_execute_fn)*wb_execute_slot;
    original_wb_setting = (highlight_setting_fn)*wb_setting_slot;
    original_cs_execute = (iq_execute_fn)*cs_execute_slot;
    original_cs_setting = (highlight_setting_fn)*cs_setting_slot;
    original_cs_commands = (cc_commands_fn)(base + CS_COMMANDS);
    calculate_cs = (iq_execute_fn)(base + CS_CALCULATE);
    __atomic_store_n(wb_setting_slot, (uintptr_t)wb_setting, __ATOMIC_RELEASE);
    __atomic_store_n(cs_setting_slot, (uintptr_t)cs_setting, __ATOMIC_RELEASE);
    __atomic_store_n(wb_execute_slot, (uintptr_t)wb_execute, __ATOMIC_RELEASE);
    __atomic_store_n(cs_execute_slot, (uintptr_t)cs_execute, __ATOMIC_RELEASE);
    int wb_result = mprotect(wb_page, 4096, PROT_READ);
    int cs_result = mprotect(cs_page, 4096, PROT_READ);
    return wb_result == 0 && cs_result == 0;
}
