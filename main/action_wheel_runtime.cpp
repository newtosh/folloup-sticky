#include "action_wheel_runtime.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>

#include "cJSON.h"
#include "display_service.h"
#include "epaper_ui/action_wheel.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lock_screen_runtime.h"
#include "overlay_runtime.h"
#include "project_assets.h"
#include "recording_service.h"
#include "storage_service.h"
#include "todoist_service.h"
#include "ui_refresh_runtime.h"

namespace action_wheel_runtime {
namespace {

constexpr const char* kTag = "ActionWheel";
constexpr int kMaxSlots = 8;

struct Info {
    Slot slot;
    const char* id;
    const char* name;
    const char* detail;
    EmbeddedIconId icon;
};

constexpr Info kCatalog[] = {
    {Slot::kRecord, "record", "Record", "Start a note", EmbeddedIconId::kMicOn},
    {Slot::kTodos, "todos", "Todos", "Local tasks", EmbeddedIconId::kCheckboxChecked},
    {Slot::kTodoist, "todoist", "Todoist", "Inbox", EmbeddedIconId::kTodoist},
    {Slot::kSummarize, "summarize", "Summarize", "AI Summary", EmbeddedIconId::kSummarize},
    {Slot::kSettings, "settings", "Settings", "Setup", EmbeddedIconId::kSettings},
    {Slot::kHome, "home", "Home", "Today", EmbeddedIconId::kHome},
    {Slot::kNotes, "notes", "Notes", "Your notes", EmbeddedIconId::kNotepad},
    {Slot::kFollowUp, "followup", "Follow up", "Pinned", EmbeddedIconId::kPin},
    {Slot::kSticky, "sticky", "Sticky", "A sticky", EmbeddedIconId::kSticky},
};

constexpr Slot kDefaults[] = {
    Slot::kRecord, Slot::kTodos,    Slot::kTodoist,
    Slot::kSummarize, Slot::kSettings, Slot::kHome,
};

std::mutex s_mutex;
bool s_ready = false;
bool s_open = false;
bool s_editor = false;
bool s_fn_down = false;
int s_highlight = 0;
int s_focus = 0;
int s_menu = 0;
int s_confirm = 0;
int s_picker = 0;
int s_count = 0;
Slot s_slots[kMaxSlots] = {};
Slot s_backup[kMaxSlots] = {};
int s_backup_count = 0;
epaper_ui::ActionWheelEditorMode s_mode = epaper_ui::ActionWheelEditorMode::kBrowse;

const Info& InfoFor(Slot slot)
{
    for (const Info& info : kCatalog) {
        if (info.slot == slot) {
            return info;
        }
    }
    return kCatalog[0];
}

bool TodoistOn()
{
    return todoist_service::GetSettings().enabled;
}

int VisibleSlots(Slot* out)
{
    int count = 0;
    const bool todoist = TodoistOn();
    for (int i = 0; i < s_count; ++i) {
        if (s_slots[i] == Slot::kTodoist && !todoist) {
            continue;
        }
        if (count < kMaxSlots) {
            out[count++] = s_slots[i];
        }
    }
    return count;
}

bool RecordingBlocks()
{
    if (!recording_service::IsInitialized()) {
        return false;
    }
    const recording_service::UiState state = recording_service::GetUiState();
    return state.armed || state.recording || state.saving || state.exporting;
}

bool OpenBlocked()
{
    return RecordingBlocks() || lock_screen_runtime::IsActive() ||
           overlay_runtime::IsShutdownModalVisible() || overlay_runtime::IsStorageModalVisible() ||
           overlay_runtime::IsSelectModalVisible() || overlay_runtime::IsKeyboardVisible();
}

Slot PreferredSlot()
{
    switch (display_service::GetCurrentScreen()) {
        case display_service::ScreenId::kTodos:
            return Slot::kTodos;
        case display_service::ScreenId::kSummarize:
            return Slot::kSummarize;
        case display_service::ScreenId::kNotes:
            return Slot::kNotes;
        case display_service::ScreenId::kFollowUp:
            return Slot::kFollowUp;
        case display_service::ScreenId::kSettings:
        case display_service::ScreenId::kWifi:
        case display_service::ScreenId::kTime:
            return Slot::kSettings;
        case display_service::ScreenId::kHome:
        default:
            return Slot::kHome;
    }
}

void ApplyDefaults()
{
    s_count = static_cast<int>(sizeof(kDefaults) / sizeof(kDefaults[0]));
    for (int i = 0; i < s_count; ++i) {
        s_slots[i] = kDefaults[i];
    }
}

bool ParseSlot(const char* text, Slot* out)
{
    if (text == nullptr) {
        return false;
    }
    for (const Info& info : kCatalog) {
        if (std::strcmp(text, info.id) == 0) {
            *out = info.slot;
            return true;
        }
    }
    return false;
}

void ApplyJson(const char* json)
{
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr) {
        return;
    }
    cJSON* slots = cJSON_GetObjectItemCaseSensitive(root, "slots");
    Slot next[kMaxSlots] = {};
    int count = 0;
    if (cJSON_IsArray(slots)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, slots) {
            if (!cJSON_IsString(item) || count >= kMaxSlots) {
                continue;
            }
            Slot slot = Slot::kHome;
            if (!ParseSlot(item->valuestring, &slot)) {
                continue;
            }
            bool duplicate = false;
            for (int i = 0; i < count; ++i) {
                if (next[i] == slot) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                next[count++] = slot;
            }
        }
    }
    cJSON_Delete(root);
    if (count == 0) {
        return;
    }
    s_count = count;
    for (int i = 0; i < count; ++i) {
        s_slots[i] = next[i];
    }
}

struct FileIo {
    char data[512] = {};
    size_t len = 0;
    bool write = false;
    bool ok = false;
};

esp_err_t FileOnMounted(const char* mount, void* raw)
{
    auto* io = static_cast<FileIo*>(raw);
    if (mount == nullptr || io == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    char path[96] = {};
    if (std::snprintf(path, sizeof(path), "%s/wheel.json", mount) >= static_cast<int>(sizeof(path))) {
        return ESP_FAIL;
    }
    if (io->write) {
        FILE* file = std::fopen(path, "wb");
        if (file == nullptr) {
            return ESP_FAIL;
        }
        const bool wrote = io->len == 0 || std::fwrite(io->data, 1, io->len, file) == io->len;
        std::fclose(file);
        io->ok = wrote;
        return wrote ? ESP_OK : ESP_FAIL;
    }
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        io->ok = true;
        return ESP_OK;
    }
    io->len = std::fread(io->data, 1, sizeof(io->data) - 1, file);
    io->data[io->len] = '\0';
    std::fclose(file);
    io->ok = true;
    return ESP_OK;
}

void LoadFromDisk()
{
    FileIo io = {};
    if (storage_service::RunWithMountedFilesystem(FileOnMounted, &io) != ESP_OK || io.len == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    ApplyJson(io.data);
}

struct SaveJob {
    char json[192];
};

void WriteJob(void* arg)
{
    auto* job = static_cast<SaveJob*>(arg);
    if (job == nullptr) {
        return;
    }
    FileIo io = {};
    io.write = true;
    io.len = std::strlen(job->json);
    if (io.len >= sizeof(io.data)) {
        io.len = sizeof(io.data) - 1;
    }
    std::memcpy(io.data, job->json, io.len);
    io.data[io.len] = '\0';
    delete job;
    (void)storage_service::RunWithMountedFilesystem(FileOnMounted, &io);
}

void QueueSaveLocked()
{
    cJSON* root = cJSON_CreateObject();
    cJSON* slots = cJSON_CreateArray();
    if (root == nullptr || slots == nullptr) {
        cJSON_Delete(root);
        cJSON_Delete(slots);
        return;
    }
    for (int i = 0; i < s_count; ++i) {
        cJSON_AddItemToArray(slots, cJSON_CreateString(InfoFor(s_slots[i]).id));
    }
    cJSON_AddItemToObject(root, "slots", slots);
    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (printed == nullptr) {
        return;
    }
    auto* job = new (std::nothrow) SaveJob();
    if (job == nullptr) {
        cJSON_free(printed);
        return;
    }
    const size_t printed_len = std::strlen(printed);
    if (printed_len >= sizeof(job->json)) {
        cJSON_free(printed);
        delete job;
        return;
    }
    std::memcpy(job->json, printed, printed_len + 1);
    cJSON_free(printed);
    if (storage_service::Defer(WriteJob, job) != ESP_OK) {
        delete job;
        ESP_LOGW(kTag, "Could not queue wheel.json");
    }
}

void RequestDraw(bool rebuild)
{
    if (!ui_refresh_runtime::IsInitialized()) {
        return;
    }
    (void)ui_refresh_runtime::ScheduleOverlay(
        ui_refresh_runtime::SurfaceKey::kOverlay, []() { return ESP_OK; },
        rebuild ? display_service::OverlayRefreshPolicy::kRebuildUnderlay
                : display_service::OverlayRefreshPolicy::kReuseUnderlaySnapshot);
}

epaper_ui::WheelSlotView ViewFor(Slot slot)
{
    const Info& info = InfoFor(slot);
    return {project_assets::GetIcon(info.icon), info.name, info.detail};
}

void FillPicker(Slot* out, int* count)
{
    int n = 0;
    const bool todoist = TodoistOn();
    for (const Info& info : kCatalog) {
        if (info.slot == Slot::kTodoist && !todoist) {
            continue;
        }
        bool have = false;
        for (int i = 0; i < s_count; ++i) {
            if (s_slots[i] == info.slot) {
                have = true;
                break;
            }
        }
        if (!have && n < 9) {
            out[n++] = info.slot;
        }
    }
    *count = n;
}

const char* Hint1(epaper_ui::ActionWheelEditorMode mode)
{
    using M = epaper_ui::ActionWheelEditorMode;
    switch (mode) {
        case M::kMenu:
            return "Up/Down picks. BOOT runs.";
        case M::kMoving:
            return "Up/Down moves this row.";
        case M::kPicker:
            return "Up/Down moves. BOOT adds.";
        case M::kConfirm:
            return "BOOT removes. Double-click cancels.";
        case M::kBrowse:
        default:
            return "Up/Down moves. BOOT opens.";
    }
}

const char* Hint2(epaper_ui::ActionWheelEditorMode mode)
{
    using M = epaper_ui::ActionWheelEditorMode;
    switch (mode) {
        case M::kMenu:
            return "Double-click cancels.";
        case M::kMoving:
            return "BOOT or center places it.";
        case M::kPicker:
            return "Double-click BOOT goes back.";
        case M::kConfirm:
            return "Back keeps the row.";
        case M::kBrowse:
        default:
            return "Double-click BOOT goes back.";
    }
}

void CopyViews(epaper_ui::ActionWheelView* wheel, epaper_ui::ActionWheelEditorView* editor)
{
    Slot visible[kMaxSlots] = {};
    int visible_count = 0;
    int saved_count = 0;
    Slot saved[kMaxSlots] = {};
    Slot picker[9] = {};
    int picker_count = 0;
    bool open = false;
    bool editor_open = false;
    int highlight = 0;
    int focus = 0;
    epaper_ui::ActionWheelEditorMode mode = epaper_ui::ActionWheelEditorMode::kBrowse;
    int menu = 0;
    int confirm = 0;
    int picker_focus = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        visible_count = VisibleSlots(visible);
        saved_count = s_count;
        for (int i = 0; i < saved_count; ++i) {
            saved[i] = s_slots[i];
        }
        FillPicker(picker, &picker_count);
        open = s_open;
        editor_open = s_editor;
        highlight = s_highlight;
        focus = s_focus;
        mode = s_mode;
        menu = s_menu;
        confirm = s_confirm;
        picker_focus = s_picker;
    }
    wheel->open = open && !editor_open;
    wheel->count = visible_count;
    wheel->highlight = highlight;
    for (int i = 0; i < visible_count; ++i) {
        wheel->slots[i] = ViewFor(visible[i]);
    }
    editor->open = editor_open;
    editor->mode = mode;
    editor->focus = focus;
    editor->menu_index = menu;
    editor->confirm_index = confirm;
    editor->picker_focus = picker_focus;
    editor->add_enabled = saved_count < kMaxSlots;
    editor->count = saved_count + 1;
    editor->hint1 = Hint1(mode);
    editor->hint2 = Hint2(mode);
    for (int i = 0; i < saved_count && i < 8; ++i) {
        editor->rows[i] = ViewFor(saved[i]);
    }
    if (saved_count < 9) {
        editor->rows[saved_count] = {nullptr, "Add slot", ""};
    }
    editor->picker_count = picker_count;
    for (int i = 0; i < picker_count; ++i) {
        editor->picker[i] = ViewFor(picker[i]);
    }
}

void DrawHook(uint8_t* framebuffer, int raw_width, int raw_height, int portrait_width,
              int portrait_height)
{
    epaper_ui::ActionWheelView wheel = {};
    epaper_ui::ActionWheelEditorView editor = {};
    CopyViews(&wheel, &editor);
    epaper_ui::DrawActionWheel(framebuffer, raw_width, raw_height, portrait_width, portrait_height,
                               wheel, editor);
}

void OpenWheelLocked()
{
    Slot visible[kMaxSlots] = {};
    const int count = VisibleSlots(visible);
    if (count == 0) {
        return;
    }
    const Slot preferred = PreferredSlot();
    s_highlight = 0;
    for (int i = 0; i < count; ++i) {
        if (visible[i] == preferred) {
            s_highlight = i;
            break;
        }
    }
    s_open = true;
    s_editor = false;
}

int BrowseRowsLocked()
{
    return s_count + 1;
}

bool AddSlotLocked(Slot slot)
{
    if (s_count >= kMaxSlots) {
        return false;
    }
    for (int i = 0; i < s_count; ++i) {
        if (s_slots[i] == slot) {
            return false;
        }
    }
    s_slots[s_count++] = slot;
    s_focus = s_count - 1;
    return true;
}

bool RemoveFocusLocked()
{
    if (s_count <= 1 || s_focus < 0 || s_focus >= s_count) {
        return false;
    }
    for (int i = s_focus; i < s_count - 1; ++i) {
        s_slots[i] = s_slots[i + 1];
    }
    --s_count;
    if (s_focus >= s_count) {
        s_focus = s_count - 1;
    }
    return true;
}

bool MoveFocusLocked(int delta)
{
    const int next = s_focus + delta;
    if (s_focus < 0 || next < 0 || s_focus >= s_count || next >= s_count) {
        return false;
    }
    const Slot swap = s_slots[s_focus];
    s_slots[s_focus] = s_slots[next];
    s_slots[next] = swap;
    s_focus = next;
    return true;
}

void BeginMoveLocked()
{
    s_backup_count = s_count;
    for (int i = 0; i < s_count; ++i) {
        s_backup[i] = s_slots[i];
    }
    s_mode = epaper_ui::ActionWheelEditorMode::kMoving;
}

void CancelMoveLocked()
{
    s_count = s_backup_count;
    for (int i = 0; i < s_backup_count; ++i) {
        s_slots[i] = s_backup[i];
    }
    if (s_focus >= s_count) {
        s_focus = s_count > 0 ? s_count - 1 : 0;
    }
    s_mode = epaper_ui::ActionWheelEditorMode::kBrowse;
}

esp_err_t SendText(httpd_req_t* request, const char* type, const char* body)
{
    httpd_resp_set_type(request, type);
    return httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HandleGet(httpd_req_t* request)
{
    char body[320] = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        int used = std::snprintf(body, sizeof(body), "{\"todoist\":%s,\"slots\":[",
                                 TodoistOn() ? "true" : "false");
        for (int i = 0; i < s_count && used > 0 && used < static_cast<int>(sizeof(body)); ++i) {
            used += std::snprintf(body + used, sizeof(body) - static_cast<size_t>(used),
                                  "%s\"%s\"", i == 0 ? "" : ",", InfoFor(s_slots[i]).id);
        }
        if (used > 0 && used < static_cast<int>(sizeof(body)) - 2) {
            body[used++] = ']';
            body[used++] = '}';
            body[used] = '\0';
        }
    }
    return SendText(request, "application/json", body);
}

esp_err_t HandlePost(httpd_req_t* request)
{
    if (request == nullptr || request->content_len <= 0 || request->content_len > 400) {
        return SendText(request, "application/json", "{\"error\":\"bad_body\"}");
    }
    char raw[401] = {};
    int received = 0;
    while (received < request->content_len) {
        const int n = httpd_req_recv(request, raw + received,
                                     static_cast<size_t>(request->content_len - received));
        if (n <= 0) {
            return SendText(request, "application/json", "{\"error\":\"bad_body\"}");
        }
        received += n;
    }
    raw[received] = '\0';
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const int before = s_count;
        Slot previous[kMaxSlots] = {};
        for (int i = 0; i < before; ++i) {
            previous[i] = s_slots[i];
        }
        ApplyJson(raw);
        bool changed = s_count != before;
        if (!changed) {
            for (int i = 0; i < s_count; ++i) {
                if (s_slots[i] != previous[i]) {
                    changed = true;
                    break;
                }
            }
        }
        if (changed) {
            QueueSaveLocked();
        }
    }
    return HandleGet(request);
}

esp_err_t HandlePage(httpd_req_t* request)
{
    static constexpr char kPage[] =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width\">"
        "<title>Action wheel</title></head><body>"
        "<h1>Action wheel</h1>"
        "<p>Up to 8. Record, Todos, Todoist, Summarize, Settings, Home, "
        "Notes, Follow up, Sticky.</p>"
        "<pre id=\"now\"></pre>"
        "<textarea id=\"slots\" rows=\"4\" cols=\"40\"></textarea><br>"
        "<button id=\"save\" type=\"button\">Save</button>"
        "<script>"
        "fetch('/api/settings/wheel').then(function(r){return r.json()}).then(function(j){"
        "document.getElementById('now').textContent=JSON.stringify(j);"
        "document.getElementById('slots').value=JSON.stringify(j.slots);});"
        "document.getElementById('save').onclick=function(){"
        "var slots; try{slots=JSON.parse(document.getElementById('slots').value)}catch(e){return}"
        "fetch('/api/settings/wheel',{method:'POST',headers:{'Content-Type':'application/json'},"
        "body:JSON.stringify({slots:slots})}).then(function(r){return r.text()}).then(function(t){"
        "document.getElementById('now').textContent=t;});};"
        "</script></body></html>";
    return SendText(request, "text/html", kPage);
}

}  // namespace

void Init()
{
    ApplyDefaults();
    LoadFromDisk();
    display_service::SetExtraOverlayDraw(DrawHook);
    s_ready = true;
    ESP_LOGI(kTag, "Action wheel ready, %d slots", s_count);
}

void RegisterPortalRoutes(httpd_handle_t server)
{
    if (server == nullptr) {
        return;
    }
    httpd_uri_t get = {};
    get.uri = "/api/settings/wheel";
    get.method = HTTP_GET;
    get.handler = HandleGet;
    httpd_uri_t post = {};
    post.uri = "/api/settings/wheel";
    post.method = HTTP_POST;
    post.handler = HandlePost;
    httpd_uri_t page = {};
    page.uri = "/wheel";
    page.method = HTTP_GET;
    page.handler = HandlePage;
    (void)httpd_register_uri_handler(server, &get);
    (void)httpd_register_uri_handler(server, &post);
    (void)httpd_register_uri_handler(server, &page);
}

void ShowEditor()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_open = false;
        s_editor = true;
        s_focus = 0;
        s_menu = 0;
        s_mode = epaper_ui::ActionWheelEditorMode::kBrowse;
    }
    RequestDraw(true);
}

void CloseAll()
{
    bool was = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        was = s_open || s_editor;
        s_open = false;
        s_editor = false;
    }
    if (was) {
        RequestDraw(true);
    }
}

ButtonEffect HandleButton(const button_service::ButtonEventInfo& event)
{
    ButtonEffect effect = {};
    if (!s_ready) {
        return effect;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    const bool fn = event.button == button_service::ButtonId::kFunction;
    const bool up = event.button == button_service::ButtonId::kUp;
    const bool down = event.button == button_service::ButtonId::kDown;
    const bool boot = event.button == button_service::ButtonId::kAction;

    if (fn && event.event == button_service::ButtonEvent::kPressDown) {
        s_fn_down = true;
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    // LONG_PRESS_START fires at 400 ms while FN is still down. Open then.
    // iot_button emits no SINGLE_CLICK after a long press, so the release
    // (LONG_PRESS_UP, then PRESS_UP) is eaten and the wheel stays open.
    // A later short press still closes, on SINGLE_CLICK. The button callback
    // only queues this onto input_callbacks; the draw is posted to ui_refresh.
    if (fn && event.event == button_service::ButtonEvent::kLongPressStart) {
        if (!s_open && !s_editor && !OpenBlocked()) {
            OpenWheelLocked();
            if (s_open) {
                effect.kind = ButtonKind::kOpen;
                RequestDraw(true);
                return effect;
            }
        }
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    if (fn && (event.event == button_service::ButtonEvent::kPressUp ||
               event.event == button_service::ButtonEvent::kLongPressUp)) {
        s_fn_down = false;
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    if ((up || down) && s_fn_down) {
        effect.kind = ButtonKind::kEat;
        return effect;
    }

    if (s_editor) {
        using M = epaper_ui::ActionWheelEditorMode;
        const bool press = event.event == button_service::ButtonEvent::kPressDown;
        const bool click = boot && event.event == button_service::ButtonEvent::kSingleClick;
        const bool back = boot && event.event == button_service::ButtonEvent::kDoubleClick;
        const int step = down ? 1 : -1;

        if (back) {
            if (s_mode == M::kMoving) {
                CancelMoveLocked();
            } else if (s_mode == M::kBrowse) {
                s_editor = false;
                effect.kind = ButtonKind::kClose;
                RequestDraw(true);
                return effect;
            } else {
                s_mode = M::kBrowse;
            }
            effect.kind = ButtonKind::kClose;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kBrowse && (up || down) && press) {
            const int rows = BrowseRowsLocked();
            const int next = s_focus + step;
            if (next >= 0 && next < rows) {
                s_focus = next;
            }
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kBrowse && click) {
            if (s_focus < s_count) {
                s_menu = 0;
                s_mode = M::kMenu;
            } else if (s_count < kMaxSlots) {
                s_picker = 0;
                s_mode = M::kPicker;
            }
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kMenu && (up || down) && press) {
            const int next = s_menu + step;
            if (next >= 0 && next < 3) {
                s_menu = next;
            }
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kMenu && click) {
            if (s_menu == 0) {
                BeginMoveLocked();
            } else if (s_menu == 1) {
                s_confirm = 0;
                s_mode = M::kConfirm;
            } else {
                s_mode = M::kBrowse;
            }
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kMoving && (up || down) && press) {
            MoveFocusLocked(step);
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kMoving &&
            (click || (fn && event.event == button_service::ButtonEvent::kSingleClick))) {
            s_mode = M::kBrowse;
            QueueSaveLocked();
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kPicker && (up || down) && press) {
            Slot picker[9] = {};
            int picker_count = 0;
            FillPicker(picker, &picker_count);
            const int next = s_picker + step;
            if (next >= 0 && next < picker_count) {
                s_picker = next;
            }
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kPicker && click) {
            Slot picker[9] = {};
            int picker_count = 0;
            FillPicker(picker, &picker_count);
            if (s_picker >= 0 && s_picker < picker_count && AddSlotLocked(picker[s_picker])) {
                QueueSaveLocked();
            }
            s_mode = M::kBrowse;
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kConfirm && (up || down) && press) {
            s_confirm = s_confirm == 0 ? 1 : 0;
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (s_mode == M::kConfirm && click) {
            if (s_confirm == 0 && RemoveFocusLocked()) {
                QueueSaveLocked();
            }
            s_mode = M::kBrowse;
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (boot && (event.event == button_service::ButtonEvent::kPressDown ||
                     event.event == button_service::ButtonEvent::kPressUp)) {
            effect.kind = ButtonKind::kEat;
            return effect;
        }
        if (boot && event.event == button_service::ButtonEvent::kLongPressStart) {
            s_editor = false;
            s_mode = M::kBrowse;
            effect.kind = ButtonKind::kRecord;
            RequestDraw(true);
            return effect;
        }
        if (up || down || fn || boot) {
            effect.kind = ButtonKind::kEat;
            return effect;
        }
        return effect;
    }

    if (!s_open) {
        return effect;
    }

    if ((up || down) && event.event == button_service::ButtonEvent::kPressDown) {
        Slot visible[kMaxSlots] = {};
        const int count = VisibleSlots(visible);
        if (count > 0) {
            s_highlight = (s_highlight + (down ? 1 : count - 1)) % count;
        }
        effect.kind = ButtonKind::kEat;
        RequestDraw(false);
        return effect;
    }
    if (down && event.event == button_service::ButtonEvent::kLongPressStart) {
        s_open = false;
        effect.kind = ButtonKind::kClose;
        RequestDraw(true);
        return effect;
    }
    if (fn && (event.event == button_service::ButtonEvent::kSingleClick ||
               event.event == button_service::ButtonEvent::kDoubleClick)) {
        s_open = false;
        effect.kind = ButtonKind::kClose;
        RequestDraw(true);
        return effect;
    }
    if (boot && event.event == button_service::ButtonEvent::kSingleClick) {
        Slot visible[kMaxSlots] = {};
        const int count = VisibleSlots(visible);
        if (count > 0) {
            if (s_highlight < 0 || s_highlight >= count) {
                s_highlight = 0;
            }
            effect.slot = visible[s_highlight];
            effect.kind = effect.slot == Slot::kRecord ? ButtonKind::kRecord : ButtonKind::kJump;
        }
        s_open = false;
        RequestDraw(true);
        return effect;
    }
    if (boot && event.event == button_service::ButtonEvent::kDoubleClick) {
        s_open = false;
        effect.kind = ButtonKind::kBack;
        RequestDraw(true);
        return effect;
    }
    if (boot && event.event == button_service::ButtonEvent::kLongPressStart) {
        s_open = false;
        effect.kind = ButtonKind::kRecord;
        RequestDraw(true);
        return effect;
    }
    if (boot && (event.event == button_service::ButtonEvent::kPressDown ||
                 event.event == button_service::ButtonEvent::kPressUp)) {
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    if (up || down || fn) {
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    return effect;
}

}  // namespace action_wheel_runtime
