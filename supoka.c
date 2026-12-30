/*
 * supoka.dll - Hachimi Edge plugin (API v3) that exports owned support cards to JSON.
 *
 * Read-only: it walks Gallop.WorkDataManager -> WorkSupportCardData -> GetSupportCardList()
 * and writes <hachimi dir>\supoka.json. It never modifies game state or network traffic.
 *
 * Triggers:
 *   - "Dump support cards" button in the Hachimi menu.
 *   - Automatically, ~1.5 s after the game updates its support card data (login, gacha,
 *     level up, limit break), via hooks on WorkSupportCardData update methods.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SUPOKA_TARGET "supoka"
#define SUPOKA_MAX_CARDS 4096
#define SUPOKA_NAME_CAP 192
#define SUPOKA_DEBOUNCE_MS 1500
#define IL2CPP_ARRAY_DATA 0x20
#define IL2CPP_STRING_LEN 0x10
#define IL2CPP_STRING_CHARS 0x14

typedef void *(*HachimiGetApiFn)(const char *name);
typedef void (*GuiMenuCallback)(void *userdata);
typedef void (*PresentCallback)(void *swapchain, void *userdata);
typedef void (*MainThreadCallback)(void);
typedef void (*Il2CppVoid1Fn)(void *self, void *arg, const void *method);

enum { INIT_ERROR = 0, INIT_OK = 1 };

typedef struct CardRow {
    int support_card_id;
    int level;
    int limit_break_count;
    int max_level;
    int exp;
    int rarity;
    char chara_name[SUPOKA_NAME_CAP];
    char title[SUPOKA_NAME_CAP];
} CardRow;

typedef struct Api {
    void (*log)(int level, const char *target, const char *message);
    int (*gui_register_menu_item)(const char *label, GuiMenuCallback callback, void *userdata);
    int (*gui_show_notification)(const char *message);
    const char *(*hachimi_get_base_dir)(void);
    int (*hachimi_register_present_callback)(PresentCallback callback, void *userdata);
    const void *(*hachimi_instance)(void);
    const void *(*hachimi_get_interceptor)(const void *hachimi);
    void *(*interceptor_hook)(const void *interceptor, void *orig_addr, void *hook_addr);
    void *(*il2cpp_get_assembly_image)(const char *assembly_name);
    void *(*il2cpp_get_class)(const void *image, const char *namespaze, const char *name);
    void *(*il2cpp_find_nested_class)(void *klass, const char *name);
    const void *(*il2cpp_get_method)(void *klass, const char *name, int args_count);
    void *(*il2cpp_get_method_addr)(void *klass, const char *name, int args_count);
    void *(*il2cpp_get_field_from_name)(void *klass, const char *name);
    void (*il2cpp_get_field_value)(void *obj, void *field, void *out_value);
    void *(*il2cpp_get_singleton_like_instance)(void *klass);
    void *(*il2cpp_unbox)(void *obj);
    void *(*il2cpp_get_main_thread)(void);
    void (*il2cpp_schedule_on_thread)(void *thread, MainThreadCallback callback);
    void *(*il2cpp_resolve_symbol)(const char *name);
} Api;

typedef void *(*RuntimeInvokeFn)(const void *method, void *obj, void **params, void **exc);
typedef void *(*ObjectGetClassFn)(void *obj);
typedef const char *(*ClassGetNameFn)(void *klass);
typedef void *(*ClassGetParentFn)(void *klass);
typedef uint32_t (*ArrayLengthFn)(void *array);
typedef void *(*FieldGetTypeFn)(void *field);
typedef void *(*ClassFromTypeFn)(const void *type);

static Api g_api;
static int g_api_ready = 0;
static RuntimeInvokeFn g_runtime_invoke = NULL;
static ObjectGetClassFn g_object_get_class = NULL;
static ClassGetNameFn g_class_get_name = NULL;
static ClassGetParentFn g_class_get_parent = NULL;
static ArrayLengthFn g_array_length = NULL;
static FieldGetTypeFn g_field_get_type = NULL;
static ClassFromTypeFn g_class_from_type = NULL;

static volatile LONG g_auto_queued = 0;
static volatile LONG g_menu_queued = 0;
static volatile LONG g_dirty = 0;
static volatile LONG64 g_dirty_tick = 0;
static volatile LONG g_last_count = -1;
static volatile LONG g_hooks_installed = 0;
static volatile LONG g_frames = 0;

/* Trampolines for the hooked WorkSupportCardData methods (all: void M(this, arg)). */
static Il2CppVoid1Fn g_orig_update_all = NULL;
static Il2CppVoid1Fn g_orig_add_list = NULL;
static Il2CppVoid1Fn g_orig_add_data = NULL;
static Il2CppVoid1Fn g_orig_update_data = NULL;

/* ------------------------------------------------------------------------- */
/* Logging and paths                                                          */
/* ------------------------------------------------------------------------- */

static void log_msg(int level, const char *message) {
    if (g_api.log) {
        g_api.log(level, SUPOKA_TARGET, message);
    }
}

static FILE *open_utf8(const char *path, const wchar_t *mode) {
    wchar_t wpath[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0])))) {
        return NULL;
    }
    return _wfopen(wpath, mode);
}

static void base_path(char *out, size_t cap, const char *file) {
    const char *base = g_api.hachimi_get_base_dir ? g_api.hachimi_get_base_dir() : NULL;
    snprintf(out, cap, "%s\\%s", base ? base : ".", file);
}

static void append_log_file(const char *message) {
    char path[MAX_PATH * 2];
    FILE *fp;
    SYSTEMTIME st;

    base_path(path, sizeof(path), "supoka.log");
    fp = open_utf8(path, L"ab");
    if (!fp) {
        return;
    }
    GetLocalTime(&st);
    fprintf(fp, "%04u-%02u-%02u %02u:%02u:%02u %s\r\n", st.wYear, st.wMonth, st.wDay, st.wHour,
            st.wMinute, st.wSecond, message);
    fclose(fp);
}

static void report(int level, const char *message, int notify) {
    log_msg(level, message);
    append_log_file(message);
    if (notify && g_api.gui_show_notification) {
        g_api.gui_show_notification(message);
    }
}

/* ------------------------------------------------------------------------- */
/* API resolution                                                             */
/* ------------------------------------------------------------------------- */

#define RESOLVE(field, name) (*(void **)&g_api.field = get_api(name))

static int load_api(HachimiGetApiFn get_api) {
    memset(&g_api, 0, sizeof(g_api));
    RESOLVE(log, "log");
    RESOLVE(gui_register_menu_item, "gui_register_menu_item");
    RESOLVE(gui_show_notification, "gui_show_notification");
    RESOLVE(hachimi_get_base_dir, "hachimi_get_base_dir");
    RESOLVE(hachimi_register_present_callback, "hachimi_register_present_callback");
    RESOLVE(hachimi_instance, "hachimi_instance");
    RESOLVE(hachimi_get_interceptor, "hachimi_get_interceptor");
    RESOLVE(interceptor_hook, "interceptor_hook");
    RESOLVE(il2cpp_get_assembly_image, "il2cpp_get_assembly_image");
    RESOLVE(il2cpp_get_class, "il2cpp_get_class");
    RESOLVE(il2cpp_find_nested_class, "il2cpp_find_nested_class");
    RESOLVE(il2cpp_get_method, "il2cpp_get_method");
    RESOLVE(il2cpp_get_method_addr, "il2cpp_get_method_addr");
    RESOLVE(il2cpp_get_field_from_name, "il2cpp_get_field_from_name");
    RESOLVE(il2cpp_get_field_value, "il2cpp_get_field_value");
    RESOLVE(il2cpp_get_singleton_like_instance, "il2cpp_get_singleton_like_instance");
    RESOLVE(il2cpp_unbox, "il2cpp_unbox");
    RESOLVE(il2cpp_get_main_thread, "il2cpp_get_main_thread");
    RESOLVE(il2cpp_schedule_on_thread, "il2cpp_schedule_on_thread");
    RESOLVE(il2cpp_resolve_symbol, "il2cpp_resolve_symbol");

    if (!g_api.log || !g_api.hachimi_get_base_dir || !g_api.il2cpp_get_assembly_image ||
        !g_api.il2cpp_get_class || !g_api.il2cpp_get_method || !g_api.il2cpp_get_field_from_name ||
        !g_api.il2cpp_get_field_value || !g_api.il2cpp_unbox || !g_api.il2cpp_resolve_symbol) {
        return 0;
    }

    *(void **)&g_runtime_invoke = g_api.il2cpp_resolve_symbol("il2cpp_runtime_invoke");
    *(void **)&g_object_get_class = g_api.il2cpp_resolve_symbol("il2cpp_object_get_class");
    *(void **)&g_class_get_name = g_api.il2cpp_resolve_symbol("il2cpp_class_get_name");
    *(void **)&g_class_get_parent = g_api.il2cpp_resolve_symbol("il2cpp_class_get_parent");
    *(void **)&g_array_length = g_api.il2cpp_resolve_symbol("il2cpp_array_length");
    *(void **)&g_field_get_type = g_api.il2cpp_resolve_symbol("il2cpp_field_get_type");
    *(void **)&g_class_from_type = g_api.il2cpp_resolve_symbol("il2cpp_class_from_type");
    if (!g_class_from_type) {
        *(void **)&g_class_from_type = g_api.il2cpp_resolve_symbol("il2cpp_class_from_il2cpp_type");
    }
    return g_runtime_invoke && g_object_get_class && g_class_get_name;
}

/* ------------------------------------------------------------------------- */
/* IL2CPP helpers                                                             */
/* ------------------------------------------------------------------------- */

static void *find_method(void *klass, const char *name, int args) {
    int depth;
    for (depth = 0; klass && depth < 8; depth++) {
        const void *method = g_api.il2cpp_get_method(klass, name, args);
        if (method) {
            return (void *)method;
        }
        klass = g_class_get_parent ? g_class_get_parent(klass) : NULL;
    }
    return NULL;
}

static void *invoke0(void *method, void *obj) {
    void *exc = NULL;
    void *result;
    if (!method) {
        return NULL;
    }
    result = g_runtime_invoke(method, obj, NULL, &exc);
    return exc ? NULL : result;
}

/* CodeStage ObscuredInt: { int currentCryptoKey; int hiddenValue; bool inited; ... } */
static int decode_obscured_int(const unsigned char *raw, int *out) {
    int key;
    int hidden;
    memcpy(&key, raw, 4);
    memcpy(&hidden, raw + 4, 4);
    *out = raw[8] ? (key ^ hidden) : 0;
    return 1;
}

static int is_obscured(void *klass) {
    const char *name = klass ? g_class_get_name(klass) : NULL;
    return name && strstr(name, "ObscuredInt") != NULL;
}

static int invoke_int(void *method, void *obj, int *out) {
    void *boxed = invoke0(method, obj);
    void *raw;
    if (!boxed) {
        return 0;
    }
    raw = g_api.il2cpp_unbox(boxed);
    if (!raw) {
        return 0;
    }
    if (is_obscured(g_object_get_class(boxed))) {
        return decode_obscured_int((const unsigned char *)raw, out);
    }
    memcpy(out, raw, 4);
    return 1;
}

static void *field_any(void *klass, const char *a, const char *b) {
    void *field = NULL;
    if (klass && a) {
        field = g_api.il2cpp_get_field_from_name(klass, a);
    }
    if (klass && !field && b) {
        field = g_api.il2cpp_get_field_from_name(klass, b);
    }
    return field;
}

static int read_field_int(void *obj, void *klass, const char *a, const char *b, int *out) {
    void *field = field_any(klass, a, b);
    unsigned char buf[32];
    void *type_class = NULL;

    if (!obj || !field) {
        return 0;
    }
    memset(buf, 0, sizeof(buf));
    g_api.il2cpp_get_field_value(obj, field, buf);
    if (g_field_get_type && g_class_from_type) {
        void *type = g_field_get_type(field);
        type_class = type ? g_class_from_type(type) : NULL;
    }
    if (is_obscured(type_class)) {
        return decode_obscured_int(buf, out);
    }
    memcpy(out, buf, 4);
    return 1;
}

/* Copies a System.String returned by a 0-arg method into UTF-8. */
static void invoke_string(void *method, void *obj, char *out, size_t cap) {
    void *str = invoke0(method, obj);
    int32_t len;
    out[0] = 0;
    if (!str) {
        return;
    }
    memcpy(&len, (unsigned char *)str + IL2CPP_STRING_LEN, 4);
    if (len <= 0 || len > 4096) {
        return;
    }
    {
        int n = WideCharToMultiByte(CP_UTF8, 0,
                                    (const wchar_t *)((unsigned char *)str + IL2CPP_STRING_CHARS), len,
                                    out, (int)cap - 1, NULL, NULL);
        out[n > 0 ? n : 0] = 0;
    }
}

/* ------------------------------------------------------------------------- */
/* Support card collection                                                    */
/* ------------------------------------------------------------------------- */

static int read_card(void *card, CardRow *row) {
    void *k;
    int ok_id;
    int ok_level;
    int ok_lb;

    memset(row, 0, sizeof(*row));
    k = g_object_get_class(card);
    if (!k) {
        return 0;
    }

    ok_id = invoke_int(find_method(k, "GetSupportCardId", 0), card, &row->support_card_id) ||
            invoke_int(find_method(k, "get_SupportCardId", 0), card, &row->support_card_id) ||
            read_field_int(card, k, "_supportCardId", "supportCardId", &row->support_card_id);
    ok_level = invoke_int(find_method(k, "get_Level", 0), card, &row->level) ||
               read_field_int(card, k, "_level", "level", &row->level);
    ok_lb = invoke_int(find_method(k, "get_LimitBreakCount", 0), card, &row->limit_break_count) ||
            read_field_int(card, k, "_limitBreakCount", "limitBreakCount", &row->limit_break_count);

    if (!invoke_int(find_method(k, "get_MaxLevel", 0), card, &row->max_level)) {
        read_field_int(card, k, "_maxLevel", "maxLevel", &row->max_level);
    }
    if (!invoke_int(find_method(k, "get_Exp", 0), card, &row->exp)) {
        read_field_int(card, k, "_exp", "exp", &row->exp);
    }
    invoke_int(find_method(k, "GetRarity", 0), card, &row->rarity);
    invoke_string(find_method(k, "GetCharaName", 0), card, row->chara_name, sizeof(row->chara_name));
    invoke_string(find_method(k, "GetTitleName", 0), card, row->title, sizeof(row->title));

    return ok_id && ok_level && ok_lb && row->support_card_id > 0;
}

static int cmp_card(const void *a, const void *b) {
    return ((const CardRow *)a)->support_card_id - ((const CardRow *)b)->support_card_id;
}

/* System.Collections.Generic.List<T>: { T[] _items; int _size; ... } */
static int collect_from_list(void *list, CardRow *rows, int cap) {
    void *lk;
    void *items_field;
    void *size_field;
    void *items = NULL;
    int size = 0;
    int i;
    int n = 0;

    if (!list) {
        return -1;
    }
    lk = g_object_get_class(list);
    items_field = field_any(lk, "_items", "items");
    size_field = field_any(lk, "_size", "size");
    if (!items_field || !size_field) {
        return -1;
    }
    g_api.il2cpp_get_field_value(list, items_field, &items);
    g_api.il2cpp_get_field_value(list, size_field, &size);
    if (size == 0) {
        return 0;
    }
    if (!items || size < 0 || size > cap) {
        return -1;
    }
    if (g_array_length && (uint32_t)size > g_array_length(items)) {
        return -1;
    }
    for (i = 0; i < size; i++) {
        void *card = ((void **)((unsigned char *)items + IL2CPP_ARRAY_DATA))[i];
        if (card && read_card(card, &rows[n])) {
            n++;
        }
    }
    return n;
}

/* Dictionary<int, SupportCardData> entry: { int hash; int next; int key; <pad>; T value; } */
static int collect_from_dic(void *dict, CardRow *rows, int cap) {
    void *dk;
    void *entries_field;
    void *count_field;
    void *entries = NULL;
    int count = 0;
    int i;
    int n = 0;

    if (!dict) {
        return -1;
    }
    dk = g_object_get_class(dict);
    entries_field = field_any(dk, "_entries", "entries");
    count_field = field_any(dk, "_count", "count");
    if (!entries_field || !count_field) {
        return -1;
    }
    g_api.il2cpp_get_field_value(dict, entries_field, &entries);
    g_api.il2cpp_get_field_value(dict, count_field, &count);
    if (count == 0) {
        return 0;
    }
    if (!entries || count < 0) {
        return -1;
    }
    if (g_array_length && (uint32_t)count > g_array_length(entries)) {
        count = (int)g_array_length(entries);
    }
    for (i = 0; i < count && n < cap; i++) {
        unsigned char *entry = (unsigned char *)entries + IL2CPP_ARRAY_DATA + (size_t)i * 24;
        int hash_code;
        void *card;
        memcpy(&hash_code, entry, 4);
        if (hash_code < 0) {
            continue;
        }
        memcpy(&card, entry + 16, sizeof(card));
        if (card && read_card(card, &rows[n])) {
            n++;
        }
    }
    return n;
}

static void *game_image(void) {
    void *image = g_api.il2cpp_get_assembly_image("umamusume.dll");
    return image ? image : g_api.il2cpp_get_assembly_image("Assembly-CSharp.dll");
}

static int collect_cards(CardRow *rows, int cap, char *err, size_t err_cap) {
    void *image = game_image();
    void *manager_class;
    void *support_class;
    void *manager = NULL;
    void *support_data = NULL;
    void *dict = NULL;
    int n;

    if (!image) {
        snprintf(err, err_cap, "supoka: game assembly is not loaded yet.");
        return -1;
    }
    manager_class = g_api.il2cpp_get_class(image, "Gallop", "WorkDataManager");
    support_class = g_api.il2cpp_get_class(image, "Gallop", "WorkSupportCardData");
    if (!manager_class || !support_class) {
        snprintf(err, err_cap, "supoka: WorkDataManager/WorkSupportCardData classes not found.");
        return -1;
    }

    if (g_api.il2cpp_get_singleton_like_instance) {
        manager = g_api.il2cpp_get_singleton_like_instance(manager_class);
    }
    if (!manager) {
        manager = invoke0(find_method(manager_class, "get_Instance", 0), NULL);
    }
    if (!manager) {
        snprintf(err, err_cap, "supoka: WorkDataManager is not ready. Log in first.");
        return -1;
    }

    support_data = invoke0(find_method(manager_class, "get_SupportCardData", 0), manager);
    if (!support_data) {
        void *f = field_any(manager_class, "<SupportCardData>k__BackingField", "_supportCardData");
        if (f) {
            g_api.il2cpp_get_field_value(manager, f, &support_data);
        }
    }
    if (!support_data) {
        snprintf(err, err_cap, "supoka: support card data is empty. Log in first.");
        return -1;
    }

    n = collect_from_list(invoke0(find_method(support_class, "GetSupportCardList", 0), support_data),
                          rows, cap);
    if (n < 0) {
        void *f = field_any(g_object_get_class(support_data), "_dataDic", "dataDic");
        if (f) {
            g_api.il2cpp_get_field_value(support_data, f, &dict);
        }
        n = collect_from_dic(dict, rows, cap);
    }
    if (n < 0) {
        snprintf(err, err_cap, "supoka: could not walk the owned support card list.");
        return -1;
    }
    qsort(rows, (size_t)n, sizeof(CardRow), cmp_card);
    return n;
}

/* ------------------------------------------------------------------------- */
/* JSON output                                                                */
/* ------------------------------------------------------------------------- */

static void json_string(FILE *fp, const char *s) {
    fputc('"', fp);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            fputc('\\', fp);
            fputc(c, fp);
        } else if (c < 0x20) {
            fprintf(fp, "\\u%04x", c);
        } else {
            fputc(c, fp);
        }
    }
    fputc('"', fp);
}

static int write_json(const char *path, const CardRow *rows, int count) {
    char tmp[MAX_PATH * 2];
    wchar_t wtmp[MAX_PATH * 2];
    wchar_t wpath[MAX_PATH * 2];
    FILE *fp;
    SYSTEMTIME st;
    int i;

    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fp = open_utf8(tmp, L"wb");
    if (!fp) {
        return 0;
    }
    GetLocalTime(&st);
    fprintf(fp, "{\n  \"source\": \"supoka\",\n");
    fprintf(fp, "  \"dumped_at\": \"%04u-%02u-%02uT%02u:%02u:%02u\",\n", st.wYear, st.wMonth,
            st.wDay, st.wHour, st.wMinute, st.wSecond);
    fprintf(fp, "  \"count\": %d,\n  \"cards\": [\n", count);
    for (i = 0; i < count; i++) {
        const CardRow *r = &rows[i];
        fprintf(fp,
                "    {\"support_card_id\": %d, \"level\": %d, \"limit_break_count\": %d, "
                "\"max_level\": %d, \"exp\": %d, \"rarity\": %d, \"chara_name\": ",
                r->support_card_id, r->level, r->limit_break_count, r->max_level, r->exp, r->rarity);
        json_string(fp, r->chara_name);
        fputs(", \"title\": ", fp);
        json_string(fp, r->title);
        fprintf(fp, "}%s\n", (i + 1 < count) ? "," : "");
    }
    fputs("  ]\n}\n", fp);
    if (fclose(fp) != 0) {
        return 0;
    }

    /* Atomic replace so readers never see a half-written file. */
    MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wtmp, (int)(sizeof(wtmp) / sizeof(wtmp[0])));
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0])));
    return MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING) != 0;
}

/* Must run on Unity's main thread. */
static void dump_supports(int manual) {
    CardRow *rows;
    char err[256];
    char path[MAX_PATH * 2];
    char note[MAX_PATH * 2 + 64];
    int count;

    if (!g_api_ready) {
        return;
    }
    rows = (CardRow *)calloc(SUPOKA_MAX_CARDS, sizeof(CardRow));
    if (!rows) {
        return;
    }
    err[0] = 0;
    count = collect_cards(rows, SUPOKA_MAX_CARDS, err, sizeof(err));
    if (count < 0) {
        if (manual) {
            report(2, err, 1);
        }
        free(rows);
        return;
    }
    if (count == 0 && !manual) {
        /* Data not loaded yet; keep the previous file. */
        free(rows);
        return;
    }

    base_path(path, sizeof(path), "supoka.json");
    if (!write_json(path, rows, count)) {
        snprintf(note, sizeof(note), "supoka: failed to write %s", path);
        report(1, note, manual);
        free(rows);
        return;
    }
    snprintf(note, sizeof(note), "supoka: wrote %d support cards to %s", count, path);
    report(3, note, manual);
    InterlockedExchange(&g_last_count, count);
    free(rows);
}

static void auto_dump_on_main(void) {
    InterlockedExchange(&g_auto_queued, 0);
    dump_supports(0);
}

static void menu_dump_on_main(void) {
    InterlockedExchange(&g_menu_queued, 0);
    dump_supports(1);
}

static void schedule_main(MainThreadCallback cb) {
    void *thread = g_api.il2cpp_get_main_thread ? g_api.il2cpp_get_main_thread() : NULL;
    if (thread && g_api.il2cpp_schedule_on_thread) {
        g_api.il2cpp_schedule_on_thread(thread, cb);
    }
}

/* ------------------------------------------------------------------------- */
/* Triggers                                                                   */
/* ------------------------------------------------------------------------- */

static void mark_dirty(void) {
    InterlockedExchange64(&g_dirty_tick, (LONG64)GetTickCount64());
    InterlockedExchange(&g_dirty, 1);
}

static void hook_update_all(void *self, void *arg, const void *method) {
    if (g_orig_update_all) g_orig_update_all(self, arg, method);
    mark_dirty();
}
static void hook_add_list(void *self, void *arg, const void *method) {
    if (g_orig_add_list) g_orig_add_list(self, arg, method);
    mark_dirty();
}
static void hook_add_data(void *self, void *arg, const void *method) {
    if (g_orig_add_data) g_orig_add_data(self, arg, method);
    mark_dirty();
}
static void hook_update_data(void *self, void *arg, const void *method) {
    if (g_orig_update_data) g_orig_update_data(self, arg, method);
    mark_dirty();
}

static int install_hook(const void *interceptor, void *klass, const char *name, void *hook,
                        Il2CppVoid1Fn *orig) {
    void *addr = g_api.il2cpp_get_method_addr(klass, name, 1);
    void *tramp;
    char buf[160];
    if (!addr) {
        snprintf(buf, sizeof(buf), "supoka: method %s not found, skipping hook", name);
        log_msg(2, buf);
        return 0;
    }
    tramp = g_api.interceptor_hook(interceptor, addr, hook);
    if (!tramp) {
        snprintf(buf, sizeof(buf), "supoka: failed to hook %s", name);
        log_msg(2, buf);
        return 0;
    }
    *(void **)orig = tramp;
    return 1;
}

static void install_hooks(void) {
    const void *hachimi;
    const void *interceptor;
    void *image;
    void *klass;
    int n = 0;

    if (!g_api.hachimi_instance || !g_api.hachimi_get_interceptor || !g_api.interceptor_hook ||
        !g_api.il2cpp_get_method_addr) {
        return;
    }
    hachimi = g_api.hachimi_instance();
    interceptor = hachimi ? g_api.hachimi_get_interceptor(hachimi) : NULL;
    image = game_image();
    klass = image ? g_api.il2cpp_get_class(image, "Gallop", "WorkSupportCardData") : NULL;
    if (!interceptor || !klass) {
        return;
    }
    n += install_hook(interceptor, klass, "UpdateAll", (void *)hook_update_all, &g_orig_update_all);
    n += install_hook(interceptor, klass, "AddSupportCardList", (void *)hook_add_list, &g_orig_add_list);
    n += install_hook(interceptor, klass, "AddSupportCardData", (void *)hook_add_data, &g_orig_add_data);
    n += install_hook(interceptor, klass, "UpdateSupportCardData", (void *)hook_update_data,
                      &g_orig_update_data);
    InterlockedExchange(&g_hooks_installed, n);
}

static void on_menu_dump(void *userdata) {
    (void)userdata;
    if (InterlockedCompareExchange(&g_menu_queued, 1, 0) == 0) {
        schedule_main(menu_dump_on_main);
    }
}

/* Render-thread tick: fires the debounced auto dump. */
static void on_present(void *swapchain, void *userdata) {
    LONG frames;
    (void)swapchain;
    (void)userdata;

    frames = InterlockedIncrement(&g_frames);
    if (!g_hooks_installed && g_last_count < 0 && (frames % 600) == 0) {
        /* Hooks unavailable: poll until the first successful dump after login. */
        mark_dirty();
    }
    if (!g_dirty) {
        return;
    }
    if ((LONG64)GetTickCount64() - g_dirty_tick < SUPOKA_DEBOUNCE_MS) {
        return;
    }
    InterlockedExchange(&g_dirty, 0);
    if (InterlockedCompareExchange(&g_auto_queued, 1, 0) == 0) {
        schedule_main(auto_dump_on_main);
    }
}

__declspec(dllexport) int hachimi_init_v3(HachimiGetApiFn get_api, int version) {
    char buf[128];
    if (version < 3 || !get_api) {
        return INIT_ERROR;
    }
    if (!load_api(get_api)) {
        if (g_api.log) {
            g_api.log(1, SUPOKA_TARGET, "Missing required Hachimi/IL2CPP API symbols.");
        }
        return INIT_ERROR;
    }
    g_api_ready = 1;
    install_hooks();
    if (g_api.gui_register_menu_item) {
        g_api.gui_register_menu_item("Dump support cards", on_menu_dump, NULL);
    }
    if (g_api.hachimi_register_present_callback) {
        g_api.hachimi_register_present_callback(on_present, NULL);
    }
    snprintf(buf, sizeof(buf), "supoka loaded (%ld/4 hooks)", (long)g_hooks_installed);
    report(3, buf, 0);
    return INIT_OK;
}
