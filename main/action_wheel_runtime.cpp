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
constexpr int kActions = 4;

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
    {Slot::kNotes, "notes", "Notes", "Your notes", EmbeddedIconId::kFolder},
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
bool s_fn_long = false;
int s_highlight = 0;
int s_focus = 0;
int s_anchor = 0;
int s_count = 0;
Slot s_slots[kMaxSlots] = {};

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

void CopyViews(epaper_ui::ActionWheelView* wheel, epaper_ui::ActionWheelEditorView* editor)
{
    Slot visible[kMaxSlots] = {};
    int visible_count = 0;
    int saved_count = 0;
    Slot saved[kMaxSlots] = {};
    bool open = false;
    bool editor_open = false;
    int highlight = 0;
    int focus = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        visible_count = VisibleSlots(visible);
        saved_count = s_count;
        for (int i = 0; i < saved_count; ++i) {
            saved[i] = s_slots[i];
        }
        open = s_open;
        editor_open = s_editor;
        highlight = s_highlight;
        focus = s_focus;
    }
    wheel->open = open && !editor_open;
    wheel->count = visible_count;
    wheel->highlight = highlight;
    for (int i = 0; i < visible_count; ++i) {
        wheel->slots[i] = ViewFor(visible[i]);
    }
    editor->open = editor_open;
    editor->focus = focus;
    editor->count = saved_count + kActions;
    for (int i = 0; i < saved_count && i < 12; ++i) {
        editor->rows[i] = ViewFor(saved[i]);
        editor->action[i] = false;
    }
    static constexpr const char* kActionNames[kActions] = {
        "Add slot", "Remove", "Move up", "Move down"};
    for (int i = 0; i < kActions; ++i) {
        const int row = saved_count + i;
        if (row >= 12) {
            break;
        }
        editor->rows[row] = {nullptr, kActionNames[i], ""};
        editor->action[row] = true;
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

int EditorRowsLocked()
{
    return s_count + kActions;
}

bool AddLocked()
{
    if (s_count >= kMaxSlots) {
        return false;
    }
    for (const Info& info : kCatalog) {
        bool have = false;
        for (int i = 0; i < s_count; ++i) {
            if (s_slots[i] == info.slot) {
                have = true;
                break;
            }
        }
        if (!have) {
            s_slots[s_count++] = info.slot;
            s_anchor = s_count - 1;
            s_focus = s_anchor;
            return true;
        }
    }
    return false;
}

bool RemoveLocked()
{
    if (s_count <= 1 || s_anchor < 0 || s_anchor >= s_count) {
        return false;
    }
    for (int i = s_anchor; i < s_count - 1; ++i) {
        s_slots[i] = s_slots[i + 1];
    }
    --s_count;
    if (s_anchor >= s_count) {
        s_anchor = s_count - 1;
    }
    if (s_focus >= EditorRowsLocked()) {
        s_focus = EditorRowsLocked() - 1;
    }
    return true;
}

bool MoveLocked(int delta)
{
    const int next = s_anchor + delta;
    if (s_anchor < 0 || next < 0 || s_anchor >= s_count || next >= s_count) {
        return false;
    }
    const Slot swap = s_slots[s_anchor];
    s_slots[s_anchor] = s_slots[next];
    s_slots[next] = swap;
    s_anchor = next;
    return true;
}

void ActivateEditorLocked()
{
    if (s_focus < s_count) {
        s_anchor = s_focus;
        return;
    }
    const int action = s_focus - s_count;
    bool changed = false;
    if (action == 0) {
        changed = AddLocked();
    } else if (action == 1) {
        changed = RemoveLocked();
    } else if (action == 2) {
        changed = MoveLocked(-1);
    } else if (action == 3) {
        changed = MoveLocked(1);
    }
    if (changed) {
        QueueSaveLocked();
    }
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
        s_anchor = 0;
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
        s_fn_long = false;
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    if (fn && event.event == button_service::ButtonEvent::kLongPressStart) {
        s_fn_long = true;
        effect.kind = ButtonKind::kEat;
        return effect;
    }
    if (fn && (event.event == button_service::ButtonEvent::kPressUp ||
               event.event == button_service::ButtonEvent::kLongPressUp)) {
        const bool open_now = s_fn_long && event.event == button_service::ButtonEvent::kLongPressUp;
        s_fn_down = false;
        s_fn_long = false;
        if (open_now && !s_open && !s_editor && !OpenBlocked()) {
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
    if ((up || down) && s_fn_down) {
        effect.kind = ButtonKind::kEat;
        return effect;
    }

    if (s_editor) {
        if ((up || down) && event.event == button_service::ButtonEvent::kPressDown) {
            const int rows = EditorRowsLocked();
            if (rows > 0) {
                s_focus = (s_focus + (down ? 1 : rows - 1)) % rows;
                if (s_focus < s_count) {
                    s_anchor = s_focus;
                }
            }
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (boot && event.event == button_service::ButtonEvent::kSingleClick) {
            ActivateEditorLocked();
            effect.kind = ButtonKind::kEat;
            RequestDraw(false);
            return effect;
        }
        if (boot && event.event == button_service::ButtonEvent::kDoubleClick) {
            s_editor = false;
            effect.kind = ButtonKind::kClose;
            RequestDraw(true);
            return effect;
        }
        if (boot && (event.event == button_service::ButtonEvent::kPressDown ||
                     event.event == button_service::ButtonEvent::kPressUp)) {
            effect.kind = ButtonKind::kEat;
            return effect;
        }
        if (boot && event.event == button_service::ButtonEvent::kLongPressStart) {
            s_editor = false;
            effect.kind = ButtonKind::kRecord;
            RequestDraw(true);
            return effect;
        }
        if (down && event.event == button_service::ButtonEvent::kLongPressStart) {
            s_editor = false;
            effect.kind = ButtonKind::kClose;
            RequestDraw(true);
            return effect;
        }
        if (up || down || fn) {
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
