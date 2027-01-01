// 編集中のプロジェクトからニコニコのIDを抽出し、確認ページを開く汎用プラグイン
// 抽出ルールと確認ページは pattern_extract.py / id_checker.py と同じ内容にしている

#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "sdk/config2.h"
#include "sdk/plugin2.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {

constexpr wchar_t PLUGIN_NAME[] = L"ニコニコID確認";
constexpr wchar_t MENU_NAME[] = L"ニコニコIDを確認";
constexpr wchar_t WINDOW_CLASS[] = L"NiconiIdCheckerProgress";
constexpr wchar_t PANEL_CLASS[] = L"NiconiIdCheckerPanel";
constexpr wchar_t HOST_NAME[] = L"commons.nicovideo.jp";
constexpr char WORK_URL[] = "https://commons.nicovideo.jp/works/";
constexpr DWORD REQUIRED_VERSION = 2011000;  // save_project_file()が追加された版
constexpr int TIMEOUT_MS = 10000;
constexpr DWORD INTERVAL_MS = 1000;
constexpr size_t MAX_BODY_SIZE = 4 * 1024 * 1024;

constexpr char OUTPUT_DIR_KEY[] = "output_dir=";
constexpr char REGISTERED_KEY[] = "registered=";
constexpr wchar_t READ_ERROR[] =
    L"プロジェクトの内容を取得できませんでした。\n"
    L"動画の出力中などの場合は、終わってからもう一度実行してください。";

constexpr int IDC_REFRESH = 1001;
constexpr int IDC_CREATE_PAGE = 1002;
constexpr int IDC_CHOOSE_DIR = 1003;
constexpr int IDC_REGISTER = 1004;
constexpr int IDC_NAME = 1101;
constexpr int IDC_ID = 1102;
constexpr int IDC_KEYWORD = 1103;
constexpr int IDC_ADD = 1104;
constexpr int IDC_DELETE = 1105;
constexpr int IDC_REGISTERED_LIST = 1106;

constexpr UINT WM_APP_PROGRESS = WM_APP + 1;  // wparam: 照会済みの件数
constexpr UINT WM_APP_FINISHED = WM_APP + 2;  // wparam: FinishResult

enum class Status { Found, NotFound, Failed };
enum FinishResult : WPARAM { FINISH_DONE, FINISH_CANCELED, FINISH_ERROR };

struct IdEntry {
    std::string id;
    std::vector<std::string> sources;
};

// 事前に登録したID。キーワードが空の場合は常に加える
struct Registration {
    std::string name;
    std::string id;
    std::string keyword;
    bool operator==(const Registration&) const = default;
};

struct Work {
    Status status = Status::Failed;
    std::string title;
    std::string image;
};

// ---- IDの抽出 ----------------------------------------------------------------

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool is_alpha(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_alnum(char c) { return is_digit(c) || is_alpha(c); }

// 「nc数字」「im数字」「sm数字」を探す。前後が英数字の場合は除外する
std::vector<std::string> find_ids_in(std::string_view text) {
    std::vector<std::string> ids;
    size_t i = 0;
    while (i + 2 < text.size()) {
        const std::string_view prefix = text.substr(i, 2);
        if ((i > 0 && is_alnum(text[i - 1])) ||
            (prefix != "nc" && prefix != "im" && prefix != "sm")) {
            ++i;
            continue;
        }
        size_t end = i + 2;
        while (end < text.size() && is_digit(text[end])) ++end;
        if (end > i + 2 && (end == text.size() || !is_alnum(text[end]))) {
            ids.emplace_back(text.substr(i, end - i));
        }
        i = end;
    }
    return ids;
}

// 「ファイル=C:\...」や「ファイル=\\server\...」の行ならファイル名を返す
std::string_view file_name_of(std::string_view line) {
    const size_t equal = line.find('=');
    if (equal == std::string_view::npos) return {};
    const std::string_view value = line.substr(equal + 1);
    const bool is_drive = value.size() >= 3 && is_alpha(value[0]) &&
                          value[1] == ':' &&
                          (value[2] == '\\' || value[2] == '/');
    if (!is_drive && !value.starts_with("\\\\")) return {};
    return line.substr(line.find_last_of("\\/") + 1);
}

std::string_view trim(std::string_view text) {
    constexpr std::string_view SPACES = " \t\r\n\v\f";
    const size_t begin = text.find_first_not_of(SPACES);
    if (begin == std::string_view::npos) return {};
    return text.substr(begin, text.find_last_not_of(SPACES) - begin + 1);
}

// 接頭辞・数値の順で比較する(桁数が多くても扱えるよう文字列のまま比較)
bool id_less(const IdEntry& a, const IdEntry& b) {
    const auto key = [](const std::string& id) {
        std::string_view number = std::string_view(id).substr(2);
        number.remove_prefix(
            std::min(number.find_first_not_of('0'), number.size()));
        return std::make_tuple(std::string_view(id).substr(0, 2),
                               number.size(), number);
    };
    return key(a.id) < key(b.id);
}

void add_source(std::vector<IdEntry>& entries, const std::string& id,
                const std::string& source) {
    auto entry = std::ranges::find(entries, id, &IdEntry::id);
    if (entry == entries.end()) {
        entries.push_back({id, {source}});
    } else if (std::ranges::find(entry->sources, source) ==
               entry->sources.end()) {
        entry->sources.push_back(source);
    }
}

// 抽出元はファイル名とし、ファイル名以外から拾ったIDは行の内容とする
std::vector<IdEntry> find_ids(std::string_view content) {
    std::vector<IdEntry> entries;
    while (!content.empty()) {
        const size_t end = content.find_first_of("\r\n");
        const std::string_view line = content.substr(0, end);
        content.remove_prefix(
            end == std::string_view::npos ? content.size() : end + 1);

        const std::string_view file_name = file_name_of(line);
        const auto ids_in_name = find_ids_in(file_name);
        for (const std::string& id : find_ids_in(line)) {
            const bool in_name = std::ranges::find(ids_in_name, id) !=
                                 ids_in_name.end();
            add_source(entries, id,
                       std::string(in_name ? file_name : trim(line)));
        }
    }
    std::ranges::stable_sort(entries, id_less);
    return entries;
}

std::wstring to_wide(std::string_view text) {
    const int length = static_cast<int>(text.size());
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, text.data(), length,
                                         nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), length, out.data(),
                        static_cast<int>(out.size()));
    return out;
}

std::string to_utf8(std::wstring_view text) {
    const int length = static_cast<int>(text.size());
    std::string out(WideCharToMultiByte(CP_UTF8, 0, text.data(), length,
                                        nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), length, out.data(),
                        static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

// プロジェクトから抽出したIDに、登録したIDを加える(キーワードの大文字・小文字は区別しない)
std::vector<IdEntry> collect_ids(
    std::string_view content, const std::vector<Registration>& registrations) {
    std::vector<IdEntry> entries = find_ids(content);
    const std::wstring text = to_wide(content);
    for (const Registration& item : registrations) {
        const std::wstring keyword = to_wide(item.keyword);
        if (keyword.empty() ||
            FindStringOrdinal(FIND_FROMSTART, text.c_str(),
                              static_cast<int>(text.size()), keyword.c_str(),
                              static_cast<int>(keyword.size()), TRUE) >= 0) {
            add_source(entries, item.id, "登録: " + item.name);
        }
    }
    std::ranges::stable_sort(entries, id_less);
    return entries;
}

// ---- 作品ページの解析 --------------------------------------------------------

void append_utf8(std::string& out, uint32_t code) {
    if (code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
        code = 0xFFFD;
    }
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

// 「&amp;」や「&#39;」などの文字参照を元の文字に戻す
std::string unescape_html(std::string_view text) {
    constexpr std::pair<std::string_view, char> NAMES[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}};
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        const size_t end =
            text[i] == '&' ? text.find(';', i) : std::string_view::npos;
        if (end == std::string_view::npos || end - i > 10) {
            out += text[i];
            continue;
        }
        const std::string name(text.substr(i + 1, end - i - 1));
        if (name.size() > 1 && name[0] == '#') {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const char* begin = name.c_str() + (hex ? 2 : 1);
            char* stop = nullptr;
            const unsigned long code = std::strtoul(begin, &stop, hex ? 16 : 10);
            if (stop != begin && *stop == '\0') {
                append_utf8(out, code);
                i = end;
                continue;
            }
        }
        const auto found = std::ranges::find(
            NAMES, name, &std::pair<std::string_view, char>::first);
        if (found == std::end(NAMES)) {
            out += text[i];
            continue;
        }
        out += found->second;
        i = end;
    }
    return out;
}

// metaタグの「property="og:..." content="..."」の値を取得する
std::string find_og_value(std::string_view html, std::string_view property) {
    constexpr std::string_view SPACES = " \t\r\n/";
    for (size_t pos = html.find("<meta"); pos != std::string_view::npos;
         pos = html.find("<meta", pos)) {
        pos += 5;
        std::string name_value, content_value;
        while (true) {
            pos = html.find_first_not_of(SPACES, pos);
            if (pos == std::string_view::npos || html[pos] == '>') break;
            const size_t name_end = html.find_first_of("= \t\r\n/>", pos);
            if (name_end == std::string_view::npos) break;
            const std::string_view name = html.substr(pos, name_end - pos);
            pos = name_end;
            if (html[pos] != '=') continue;
            ++pos;
            if (pos >= html.size()) break;
            std::string_view value;
            if (html[pos] == '"' || html[pos] == '\'') {
                const size_t end = html.find(html[pos], pos + 1);
                if (end == std::string_view::npos) break;
                value = html.substr(pos + 1, end - pos - 1);
                pos = end + 1;
            } else {
                const size_t end =
                    std::min(html.find_first_of(" \t\r\n>", pos), html.size());
                value = html.substr(pos, end - pos);
                pos = end;
            }
            if (name == "property") name_value = value;
            if (name == "content") content_value = unescape_html(value);
        }
        if (name_value == property) return content_value;
        if (pos == std::string_view::npos) break;
    }
    return {};
}

// ---- ニコニ・コモンズへの照会 ------------------------------------------------

struct InternetCloser {
    void operator()(HINTERNET handle) const { WinHttpCloseHandle(handle); }
};
using InternetHandle = std::unique_ptr<void, InternetCloser>;

Work parse_work(const std::string& body) {
    Work work;
    work.title = find_og_value(body, "og:title");
    if (work.title.empty()) return {};
    work.image = find_og_value(body, "og:image");
    if (!work.image.starts_with("https://")) work.image.clear();
    work.status = Status::Found;
    return work;
}

Work fetch_work(HINTERNET connection, const std::string& id) {
    const std::wstring path = L"/works/" + std::wstring(id.begin(), id.end());
    const InternetHandle request(WinHttpOpenRequest(
        connection, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request ||
        !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return {};
    }

    DWORD code = 0;
    DWORD code_size = sizeof(code);
    if (!WinHttpQueryHeaders(
            request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &code, &code_size,
            WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    if (code == 404) return {Status::NotFound, {}, {}};
    if (code != 200) return {};

    std::string body;
    char buffer[8192];
    while (true) {
        DWORD size = 0;
        if (!WinHttpReadData(request.get(), buffer, sizeof(buffer), &size)) {
            return {};
        }
        if (size == 0) break;
        body.append(buffer, size);
        if (body.size() > MAX_BODY_SIZE) return {};
    }
    return parse_work(body);
}

// ---- 確認ページの作成 --------------------------------------------------------

constexpr char PAGE_BEFORE_SUMMARY[] = R"HTML(<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="referrer" content="no-referrer">
<title>ID確認結果</title>
<style>
:root { color-scheme: light dark; }
body { font-family: "Yu Gothic UI", Meiryo, sans-serif; margin: 2rem; }
table { border-collapse: collapse; width: 100%; }
th, td { border-bottom: 1px solid #8886; padding: .6rem; text-align: left; }
td { overflow-wrap: anywhere; }
th, .id, .status { white-space: nowrap; }
img { display: block; width: 160px; height: 90px; object-fit: contain; }
ul { margin: 0; padding-left: 1.2rem; max-height: 8rem; overflow: auto; }
.actions { position: sticky; top: 0; padding: .6rem 0; background: Canvas; }
button { font: inherit; padding: .4rem 1rem; }
input { width: 1.2rem; height: 1.2rem; }
.status { font-weight: bold; }
.found { color: light-dark(#17713a, #6fd692); }
.missing { color: light-dark(#b3261e, #ff9b93); }
.failed { color: light-dark(#8a5300, #f0b65c); }
</style>
</head>
<body>
<h1>ID確認結果</h1>
<p>)HTML";
constexpr char PAGE_BEFORE_ROWS[] = R"HTML(</p>
<p>タイトル・サムネイルと抽出元を見比べて、意図した素材か確認してください。</p>
<p>使用していないものはチェックを外すと、コピーの対象外になります。</p>
<p class="actions"><button type="button" id="copy"></button>
<span id="message" role="status"></span></p>
<table>
<thead><tr><th><input type="checkbox" id="all" autocomplete="off"
aria-label="すべて選択"></th><th>サムネイル</th><th>ID</th><th>タイトル</th><th>抽出元</th>
<th>状態</th></tr></thead>
<tbody>
)HTML";
constexpr char PAGE_AFTER_ROWS[] = R"HTML(
</tbody>
</table>
<script>
const all = document.getElementById("all");
const copy = document.getElementById("copy");
const message = document.getElementById("message");
const items = [...document.querySelectorAll("tbody input")];
const selected = () => items.filter(item => item.checked);
function update() {
  const count = selected().length;
  copy.textContent = `選択した${count}件のIDをコピー`;
  copy.disabled = count === 0;
  all.checked = count === items.length;
  all.indeterminate = count > 0 && count < items.length;
  message.textContent = "";
}
all.addEventListener("change", () => {
  items.forEach(item => { item.checked = all.checked; });
  update();
});
items.forEach(item => item.addEventListener("change", update));
copy.addEventListener("click", async () => {
  const ids = selected().map(item => item.value);
  try {
    await navigator.clipboard.writeText(ids.join("\n"));
    message.textContent = `${ids.length}件コピーしました`;
  } catch {
    message.textContent = "コピーできませんでした";
  }
});
update();
</script>
</body>
</html>
)HTML";

const char* status_text(Status status) {
    switch (status) {
        case Status::Found: return "確認済み";
        case Status::NotFound: return "見つからない";
        default: return "取得失敗";
    }
}

const char* status_class(Status status) {
    switch (status) {
        case Status::Found: return "found";
        case Status::NotFound: return "missing";
        default: return "failed";
    }
}

std::string escape_html(std::string_view text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#x27;"; break;
            default: out += c;
        }
    }
    return out;
}

std::string build_row(const IdEntry& entry, const Work& work) {
    const std::string& id = entry.id;
    std::string row = "<tr><td><input type=\"checkbox\" value=\"" + id +
                      "\" autocomplete=\"off\" aria-label=\"" + id + "を選択\"";
    if (work.status == Status::Found) row += " checked";
    row += "></td><td>";
    row += work.image.empty() ? "-"
                              : "<img src=\"" + escape_html(work.image) +
                                    "\" alt=\"\" loading=\"lazy\">";
    row += "</td><td class=\"id\"><a href=\"" + (WORK_URL + id) +
           "\" target=\"_blank\" rel=\"noopener\">" + id + "</a></td><td>";
    row += work.title.empty() ? "-" : escape_html(work.title);
    row += "</td><td><ul>";
    for (const std::string& source : entry.sources) {
        row += "<li>" + escape_html(source) + "</li>";
    }
    row += std::string("</ul></td><td class=\"status ") +
           status_class(work.status) + "\">" + status_text(work.status) +
           "</td></tr>";
    return row;
}

std::string build_page(const std::vector<IdEntry>& entries,
                       const std::vector<Work>& works) {
    std::string summary;
    for (const Status status :
         {Status::Found, Status::NotFound, Status::Failed}) {
        if (!summary.empty()) summary += " / ";
        summary += std::string(status_text(status)) + ": " +
                   std::to_string(
                       std::ranges::count(works, status, &Work::status)) +
                   "件";
    }
    std::string rows;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) rows += "\n";
        rows += build_row(entries[i], works[i]);
    }
    return PAGE_BEFORE_SUMMARY + summary + PAGE_BEFORE_ROWS + rows +
           PAGE_AFTER_ROWS;
}

// ---- プラグイン本体 ----------------------------------------------------------

EDIT_HANDLE* g_edit = nullptr;
HANDLE g_cancel_event = nullptr;
HWND g_window = nullptr;
HWND g_label = nullptr;
HFONT g_font = nullptr;
std::thread g_worker;
size_t g_total = 0;

CONFIG_HANDLE* g_config = nullptr;
HWND g_panel = nullptr;
HWND g_list = nullptr;
HWND g_path_label = nullptr;
HWND g_count_label = nullptr;
HFONT g_panel_font = nullptr;
HBRUSH g_panel_brush = nullptr;
UINT g_panel_dpi = 0;
std::filesystem::path g_output_dir;  // 空の場合は一時フォルダー
std::vector<Registration> g_registrations;
bool g_register_dialog_open = false;
std::filesystem::path g_page_path;   // 照会中・照会直後の確認ページ

HINSTANCE plugin_instance() {
    return reinterpret_cast<HINSTANCE>(&__ImageBase);
}

std::filesystem::path output_dir() {
    return g_output_dir.empty() ? std::filesystem::temp_directory_path()
                                : g_output_dir;
}

void update_list(const std::vector<IdEntry>& entries);

void show_message(const wchar_t* text, UINT icon) {
    MessageBoxW(g_edit->get_host_app_window(), text, PLUGIN_NAME, MB_OK | icon);
}

// 別スレッドで実行する。1秒間隔で1件ずつ照会し、確認ページを保存する
FinishResult check_ids(const std::vector<IdEntry>& entries,
                       const std::filesystem::path& page_path, HWND window) {
    const InternetHandle session(
        WinHttpOpen(L"Mozilla/5.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return FINISH_ERROR;
    WinHttpSetTimeouts(session.get(), TIMEOUT_MS, TIMEOUT_MS, TIMEOUT_MS,
                       TIMEOUT_MS);
    const InternetHandle connection(WinHttpConnect(
        session.get(), HOST_NAME, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection) return FINISH_ERROR;

    std::vector<Work> works;
    for (const IdEntry& entry : entries) {
        // サーバーに負荷をかけないよう、2件目以降は間隔を空ける
        const DWORD wait = works.empty() ? 0 : INTERVAL_MS;
        if (WaitForSingleObject(g_cancel_event, wait) != WAIT_TIMEOUT) {
            return FINISH_CANCELED;
        }
        works.push_back(fetch_work(connection.get(), entry.id));
        PostMessageW(window, WM_APP_PROGRESS, works.size(), 0);
    }
    if (WaitForSingleObject(g_cancel_event, 0) != WAIT_TIMEOUT) {
        return FINISH_CANCELED;
    }

    std::ofstream file(page_path, std::ios::binary | std::ios::trunc);
    file << build_page(entries, works);
    file.close();
    return file ? FINISH_DONE : FINISH_ERROR;
}

void run_worker(const std::vector<IdEntry>& entries,
                const std::filesystem::path& page_path, HWND window) {
    FinishResult result = FINISH_ERROR;
    try {
        result = check_ids(entries, page_path, window);
    } catch (...) {
        // 例外でAviUtl2ごと終了しないよう、エラーとして扱う
    }
    PostMessageW(window, WM_APP_FINISHED, result, 0);
}

void request_cancel() {
    SetEvent(g_cancel_event);
    SetWindowTextW(g_label, L"中止しています...");
    EnableWindow(GetDlgItem(g_window, IDCANCEL), FALSE);
}

void finish(FinishResult result) {
    g_worker.join();
    DestroyWindow(g_window);
    if (result == FINISH_ERROR) {
        show_message(L"確認ページを作成できませんでした。\n"
                     L"保存先に書き込めるか確認してください。",
                     MB_ICONERROR);
    } else if (result == FINISH_DONE) {
        const HINSTANCE opened =
            ShellExecuteW(nullptr, L"open", g_page_path.c_str(), nullptr,
                          nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(opened) <= 32) {
            show_message(L"確認ページをブラウザーで開けませんでした。",
                         MB_ICONERROR);
        }
    }
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam,
                             LPARAM lparam) {
    switch (message) {
        case WM_APP_PROGRESS:
            if (WaitForSingleObject(g_cancel_event, 0) == WAIT_TIMEOUT) {
                const std::wstring text = L"照会中... " +
                                          std::to_wstring(wparam) + L" / " +
                                          std::to_wstring(g_total) + L" 件";
                SetWindowTextW(g_label, text.c_str());
            }
            return 0;
        case WM_APP_FINISHED:
            finish(static_cast<FinishResult>(wparam));
            return 0;
        case WM_COMMAND:
            if (LOWORD(wparam) == IDCANCEL) request_cancel();
            return 0;
        case WM_CLOSE:
            request_cancel();
            return 0;
        case WM_DESTROY:
            g_window = nullptr;
            g_label = nullptr;
            if (g_font) DeleteObject(g_font);
            g_font = nullptr;
            return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

bool create_progress_window() {
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = plugin_instance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = WINDOW_CLASS;
    RegisterClassExW(&wc);  // 登録済みの場合は失敗するが、そのまま使える

    const HWND owner = g_edit->get_host_app_window();
    const UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
    const auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
    constexpr DWORD STYLE = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT size = {0, 0, px(300), px(100)};
    AdjustWindowRectExForDpi(&size, STYLE, FALSE, 0, dpi);
    const int width = size.right - size.left;
    const int height = size.bottom - size.top;
    RECT base = {};
    if (!owner || !GetWindowRect(owner, &base)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &base, 0);
    }

    g_window = CreateWindowExW(
        0, WINDOW_CLASS, PLUGIN_NAME, STYLE,
        (base.left + base.right - width) / 2,
        (base.top + base.bottom - height) / 2, width, height, owner, nullptr,
        plugin_instance(), nullptr);
    if (!g_window) return false;
    g_label = CreateWindowExW(
        0, L"STATIC", L"照会を開始しています...", WS_CHILD | WS_VISIBLE,
        px(16), px(16), px(268), px(24), g_window, nullptr, plugin_instance(),
        nullptr);
    const HWND button = CreateWindowExW(
        0, L"BUTTON", L"中止", WS_CHILD | WS_VISIBLE | WS_TABSTOP, px(196),
        px(56), px(88), px(28), g_window, reinterpret_cast<HMENU>(IDCANCEL),
        plugin_instance(), nullptr);

    NONCLIENTMETRICSW metrics = {sizeof(metrics)};
    if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics),
                                   &metrics, 0, dpi)) {
        g_font = CreateFontIndirectW(&metrics.lfMessageFont);
        for (const HWND child : {g_label, button}) {
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(g_font),
                         FALSE);
        }
    }
    ShowWindow(g_window, SW_SHOW);
    return true;
}

// 未保存の内容と全シーンを扱うため、プロジェクトを一時ファイルに書き出して読む
bool read_project(std::string& content) {
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        (L"niconi_id_checker_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
         std::to_wstring(GetTickCount64()) + L".aup2");
    bool succeeded = g_edit->save_project_file(path.c_str());
    if (succeeded) {
        std::ifstream file(path, std::ios::binary);
        content.assign(std::istreambuf_iterator<char>(file), {});
        succeeded = !content.empty() && !file.bad();
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    return succeeded;
}

void start_check() {
    if (g_worker.joinable()) {
        if (g_window) SetForegroundWindow(g_window);
        return;
    }
    std::error_code ignored;
    if (!std::filesystem::is_directory(output_dir(), ignored)) {
        show_message(
            (L"確認ページの保存先が見つかりません。\n"
             L"「ニコニコID確認」ウィンドウの「保存先を変更」で"
             L"選び直してください。\n\n" + output_dir().wstring()).c_str(),
            MB_ICONERROR);
        return;
    }
    std::string content;
    if (!read_project(content)) {
        show_message(READ_ERROR, MB_ICONERROR);
        return;
    }
    std::vector<IdEntry> entries = collect_ids(content, g_registrations);
    update_list(entries);
    if (entries.empty()) {
        show_message(L"ニコニコのIDは見つかりませんでした。",
                     MB_ICONINFORMATION);
        return;
    }
    if (!g_cancel_event) {
        g_cancel_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    if (!g_cancel_event || !create_progress_window()) {
        show_message(L"照会を開始できませんでした。", MB_ICONERROR);
        return;
    }
    ResetEvent(g_cancel_event);
    g_total = entries.size();
    g_page_path = output_dir() / L"niconico_id_check.html";
    try {
        g_worker = std::thread(run_worker, std::move(entries), g_page_path,
                               g_window);
    } catch (...) {
        DestroyWindow(g_window);
        throw;
    }
}

// ---- ID一覧ウィンドウ --------------------------------------------------------

// 保存先と登録したIDは、プラグインと同じ場所の niconi_id_checker.ini に記憶する
std::filesystem::path settings_path() {
    wchar_t path[MAX_PATH * 4] = {};
    GetModuleFileNameW(plugin_instance(), path, static_cast<DWORD>(std::size(path)));
    return std::filesystem::path(path).replace_extension(L".ini");
}

bool is_valid_id(const std::string& id) {
    const auto found = find_ids_in(id);
    return found.size() == 1 && found[0] == id;
}

void load_settings() {
    std::ifstream file(settings_path(), std::ios::binary);
    std::string line;
    while (std::getline(file, line)) {
        if (line.ends_with('\r')) line.pop_back();
        const std::string_view value = line;
        if (value.starts_with(OUTPUT_DIR_KEY)) {
            g_output_dir =
                to_wide(trim(value.substr(std::size(OUTPUT_DIR_KEY) - 1)));
        } else if (value.starts_with(REGISTERED_KEY)) {
            // registered=ID<タブ>名前<タブ>キーワード
            const size_t id = std::size(REGISTERED_KEY) - 1;
            const size_t name = value.find('\t', id);
            if (name == std::string_view::npos) continue;
            const size_t keyword = value.find('\t', name + 1);
            if (keyword == std::string_view::npos) continue;
            Registration item = {
                std::string(value.substr(name + 1, keyword - name - 1)),
                std::string(value.substr(id, name - id)),
                std::string(value.substr(keyword + 1))};
            if (is_valid_id(item.id)) g_registrations.push_back(std::move(item));
        }
    }
}

// 書き込みに失敗しても登録内容を失わないよう、別名で保存してから置き換える
bool save_settings() {
    const std::filesystem::path path = settings_path();
    std::filesystem::path temporary = path;
    temporary += L".tmp";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!g_output_dir.empty()) {
        file << OUTPUT_DIR_KEY << to_utf8(g_output_dir.wstring()) << "\r\n";
    }
    for (const Registration& item : g_registrations) {
        file << REGISTERED_KEY << item.id << '\t' << item.name << '\t'
             << item.keyword << "\r\n";
    }
    file.close();
    return !file.fail() && MoveFileExW(temporary.c_str(), path.c_str(),
                                       MOVEFILE_REPLACE_EXISTING);
}

void update_path_label() {
    SetWindowTextW(g_path_label,
                   (L"保存先: " + output_dir().wstring()).c_str());
}

// IDを一覧に表示する。抽出元が複数ある場合は、2件目以降を次の行に並べる
void update_list(const std::vector<IdEntry>& entries) {
    if (!g_panel) return;
    SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g_list);
    int row = 0;
    for (const IdEntry& entry : entries) {
        for (size_t i = 0; i < entry.sources.size(); ++i) {
            std::wstring id = i == 0 ? to_wide(entry.id) : L"";
            std::wstring source = to_wide(entry.sources[i]);
            LVITEMW item = {};
            item.mask = LVIF_TEXT;
            item.iItem = row;
            item.pszText = id.data();
            ListView_InsertItem(g_list, &item);
            ListView_SetItemText(g_list, row, 1, source.data());
            ++row;
        }
    }
    for (const int column : {0, 1}) {
        ListView_SetColumnWidth(g_list, column, LVSCW_AUTOSIZE);
    }
    SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_list, nullptr, TRUE);
    const std::wstring text =
        entries.empty() ? L"IDは見つかりませんでした"
                        : L"ID: " + std::to_wstring(entries.size()) + L" 件";
    SetWindowTextW(g_count_label, text.c_str());
}

void refresh_list() {
    std::string content;
    if (read_project(content)) {
        update_list(collect_ids(content, g_registrations));
    } else {
        show_message(READ_ERROR, MB_ICONERROR);
    }
}

void choose_output_dir() {
    const HRESULT initialized = CoInitializeEx(
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog* dialog = nullptr;
    HRESULT result = CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                      CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&dialog));
    PWSTR path = nullptr;
    if (SUCCEEDED(result)) {
        FILEOPENDIALOGOPTIONS options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(L"確認ページの保存先を選択");
        IShellItem* current = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(
                output_dir().c_str(), nullptr, IID_PPV_ARGS(&current)))) {
            dialog->SetFolder(current);
            current->Release();
        }
        result = dialog->Show(g_edit->get_host_app_window());
        IShellItem* selected = nullptr;
        if (SUCCEEDED(result)) result = dialog->GetResult(&selected);
        if (selected) {
            result = selected->GetDisplayName(SIGDN_FILESYSPATH, &path);
            selected->Release();
        }
        dialog->Release();
    }
    if (path) {
        g_output_dir = path;
        CoTaskMemFree(path);
        update_path_label();
        if (!save_settings()) {
            show_message(L"保存先を記憶できませんでした。\n"
                         L"AviUtl2を終了するまでは、選んだ保存先を使います。",
                         MB_ICONWARNING);
        }
    } else if (FAILED(result) &&
               result != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        show_message(L"保存先を選択できませんでした。", MB_ICONERROR);
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
}

// style.confの色を取得する(0xRRGGBBをCOLORREFに変換)
COLORREF style_color(const char* key, int system_color) {
    if (!g_config) return GetSysColor(system_color);
    const int code = g_config->get_color_code(g_config, key);
    return RGB((code >> 16) & 0xFF, (code >> 8) & 0xFF, code & 0xFF);
}

// ボタンは幅に収まらなければ折り返し、残りを一覧に割り当てる
void layout_panel() {
    const UINT dpi = GetDpiForWindow(g_panel);
    const auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
    if (dpi != g_panel_dpi) {
        NONCLIENTMETRICSW metrics = {sizeof(metrics)};
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics),
                                   &metrics, 0, dpi);
        const HFONT font = CreateFontIndirectW(&metrics.lfMessageFont);
        EnumChildWindows(
            g_panel,
            [](HWND child, LPARAM value) -> BOOL {
                SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(value),
                             TRUE);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(font));
        if (g_panel_font) DeleteObject(g_panel_font);
        g_panel_font = font;
        g_panel_dpi = dpi;
        for (const int column : {0, 1}) {
            ListView_SetColumnWidth(g_list, column, LVSCW_AUTOSIZE);
        }
    }
    RECT client = {};
    GetClientRect(g_panel, &client);
    const int margin = px(8);
    const int width = std::max<int>(client.right - margin * 2, 0);
    const int button_height = px(22);
    int x = margin;
    int y = margin;
    const std::pair<int, int> buttons[] = {
        {IDC_REFRESH, px(76)},
        {IDC_CREATE_PAGE, px(108)},
        {IDC_CHOOSE_DIR, px(88)},
        {IDC_REGISTER, px(72)}};
    for (const auto& [id, button_width] : buttons) {
        if (x > margin && x + button_width > margin + width) {
            x = margin;
            y += button_height + px(6);
        }
        MoveWindow(GetDlgItem(g_panel, id), x, y, button_width, button_height,
                   TRUE);
        x += button_width + px(6);
    }
    y += button_height + margin;
    for (const HWND label : {g_path_label, g_count_label}) {
        MoveWindow(label, margin, y, width, px(20), TRUE);
        y += px(22);
    }
    MoveWindow(g_list, margin, y, width,
               std::max<int>(client.bottom - y - margin, 0), TRUE);
}

// ---- IDの登録画面 ------------------------------------------------------------

// 入力欄の文字列を取得する。設定ファイルの区切りと重ならないよう制御文字は空白にする
std::string dialog_text(HWND dialog, int id) {
    wchar_t buffer[256] = {};
    GetDlgItemTextW(dialog, id, buffer, static_cast<int>(std::size(buffer)));
    std::string text = to_utf8(buffer);
    for (char& c : text) {
        if (c >= 0 && c < ' ') c = ' ';
    }
    return std::string(trim(text));
}

void update_registered_list(HWND dialog) {
    const HWND list = GetDlgItem(dialog, IDC_REGISTERED_LIST);
    ListView_DeleteAllItems(list);
    for (int row = 0; row < static_cast<int>(g_registrations.size()); ++row) {
        const Registration& item = g_registrations[row];
        std::wstring columns[] = {
            to_wide(item.name), to_wide(item.id),
            item.keyword.empty() ? L"(常に加える)" : to_wide(item.keyword)};
        LVITEMW info = {};
        info.mask = LVIF_TEXT;
        info.iItem = row;
        info.pszText = columns[0].data();
        ListView_InsertItem(list, &info);
        ListView_SetItemText(list, row, 1, columns[1].data());
        ListView_SetItemText(list, row, 2, columns[2].data());
    }
    EnableWindow(GetDlgItem(dialog, IDC_DELETE), FALSE);
}

void apply_registrations(HWND dialog) {
    update_registered_list(dialog);
    SetWindowLongPtrW(dialog, GWLP_USERDATA, TRUE);  // 変更あり
    if (!save_settings()) {
        MessageBoxW(dialog,
                    L"登録内容を保存できませんでした。\n"
                    L"AviUtl2を終了するまでは、この内容を使います。",
                    PLUGIN_NAME, MB_OK | MB_ICONWARNING);
    }
}

void add_registration(HWND dialog) {
    const Registration item = {dialog_text(dialog, IDC_NAME),
                               dialog_text(dialog, IDC_ID),
                               dialog_text(dialog, IDC_KEYWORD)};
    const wchar_t* error = nullptr;
    int focus = IDC_NAME;
    if (item.name.empty()) {
        error = L"名前を入力してください。";
    } else if (!is_valid_id(item.id)) {
        error = L"IDは nc・im・sm(小文字)と半角数字で入力してください。\n例: nc123";
        focus = IDC_ID;
    } else if (std::ranges::find(g_registrations, item) !=
               g_registrations.end()) {
        error = L"同じ内容がすでに登録されています。";
    }
    if (error) {
        MessageBoxW(dialog, error, PLUGIN_NAME, MB_OK | MB_ICONWARNING);
    } else {
        g_registrations.push_back(item);
        for (const int id : {IDC_NAME, IDC_ID, IDC_KEYWORD}) {
            SetDlgItemTextW(dialog, id, L"");
        }
        apply_registrations(dialog);
    }
    SetFocus(GetDlgItem(dialog, focus));
}

void delete_registration(HWND dialog) {
    const int row = ListView_GetNextItem(
        GetDlgItem(dialog, IDC_REGISTERED_LIST), -1, LVNI_SELECTED);
    if (row < 0 || row >= static_cast<int>(g_registrations.size())) return;
    g_registrations.erase(g_registrations.begin() + row);
    apply_registrations(dialog);
    SetFocus(GetDlgItem(dialog, IDC_NAME));
}

void create_register_controls(HWND dialog) {
    const HWND owner = GetWindow(dialog, GW_OWNER);
    const UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForWindow(dialog);
    const auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
    NONCLIENTMETRICSW metrics = {sizeof(metrics)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics),
                               &metrics, 0, dpi);
    const HFONT font = CreateFontIndirectW(&metrics.lfMessageFont);
    SetPropW(dialog, L"Font", font);
    const auto add = [&](const wchar_t* type, const wchar_t* text, DWORD style,
                         int id, int x, int y, int width, int height) {
        const HWND control = CreateWindowExW(
            0, type, text, WS_CHILD | WS_VISIBLE | style, px(x), px(y),
            px(width), px(height), dialog,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            plugin_instance(), nullptr);
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        return control;
    };

    const std::pair<const wchar_t*, int> fields[] = {
        {L"名前", IDC_NAME}, {L"ID", IDC_ID}, {L"キーワード", IDC_KEYWORD}};
    int y = 12;
    for (const auto& [label, id] : fields) {
        add(L"STATIC", label, 0, 0, 12, y + 3, 72, 20);
        const HWND edit = add(L"EDIT", L"",
                              WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, id, 88,
                              y, 260, 22);
        SendMessageW(edit, EM_SETLIMITTEXT, 100, 0);
        y += 28;
    }
    add(L"BUTTON", L"追加", WS_TABSTOP | BS_DEFPUSHBUTTON, IDC_ADD, 356, 68, 72,
        22);
    add(L"STATIC",
        L"キーワードが空欄なら、常に一覧へ加えます。入力すると、プロジェクト内に"
        L"その文字(ファイル名など)があるときだけ加えます。",
        SS_NOPREFIX, 0, 12, 98, 416, 36);
    const HWND list =
        add(WC_LISTVIEWW, L"",
            WS_BORDER | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL |
                LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
            IDC_REGISTERED_LIST, 12, 140, 416, 150);
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT);
    const std::pair<const wchar_t*, int> columns[] = {
        {L"名前", 150}, {L"ID", 100}, {L"キーワード", 140}};
    for (int i = 0; i < static_cast<int>(std::size(columns)); ++i) {
        LVCOLUMNW info = {};
        info.mask = LVCF_TEXT | LVCF_WIDTH;
        info.pszText = const_cast<wchar_t*>(columns[i].first);
        info.cx = px(columns[i].second);
        ListView_InsertColumn(list, i, &info);
    }
    add(L"BUTTON", L"削除", WS_TABSTOP, IDC_DELETE, 12, 298, 72, 22);
    add(L"BUTTON", L"閉じる", WS_TABSTOP, IDCANCEL, 356, 298, 72, 22);
    SendMessageW(dialog, DM_SETDEFID, IDC_ADD, 0);

    RECT size = {0, 0, px(440), px(332)};
    AdjustWindowRectExForDpi(&size, GetWindowLongW(dialog, GWL_STYLE), FALSE,
                             GetWindowLongW(dialog, GWL_EXSTYLE), dpi);
    RECT base = {};
    if (!owner || !GetWindowRect(owner, &base)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &base, 0);
    }
    const int width = size.right - size.left;
    const int height = size.bottom - size.top;
    SetWindowPos(dialog, nullptr, (base.left + base.right - width) / 2,
                 (base.top + base.bottom - height) / 2, width, height,
                 SWP_NOZORDER);
}

INT_PTR CALLBACK register_proc(HWND dialog, UINT message, WPARAM wparam,
                               LPARAM lparam) {
    try {
        switch (message) {
            case WM_INITDIALOG:
                SetWindowTextW(dialog, L"IDの登録");
                create_register_controls(dialog);
                update_registered_list(dialog);
                SetFocus(GetDlgItem(dialog, IDC_NAME));
                return FALSE;
            case WM_COMMAND:
                switch (LOWORD(wparam)) {
                    case IDC_ADD: add_registration(dialog); return TRUE;
                    case IDC_DELETE: delete_registration(dialog); return TRUE;
                    case IDCANCEL:
                        EndDialog(dialog,
                                  GetWindowLongPtrW(dialog, GWLP_USERDATA));
                        return TRUE;
                }
                break;
            case WM_NOTIFY: {
                const auto* header = reinterpret_cast<const NMHDR*>(lparam);
                if (header->idFrom == IDC_REGISTERED_LIST &&
                    header->code == LVN_ITEMCHANGED) {
                    EnableWindow(GetDlgItem(dialog, IDC_DELETE),
                                 ListView_GetSelectedCount(header->hwndFrom) > 0);
                }
                break;
            }
            case WM_NCDESTROY:
                DeleteObject(RemovePropW(dialog, L"Font"));
                break;
        }
    } catch (...) {
        MessageBoxW(dialog, L"エラーが発生しました。", PLUGIN_NAME,
                    MB_OK | MB_ICONERROR);
    }
    return FALSE;
}

void show_register_dialog() {
    if (g_register_dialog_open) return;
    // 部品はWM_INITDIALOGで作るため、空のテンプレートを渡す
    struct {
        DLGTEMPLATE header;
        WORD menu, window_class, title;
    } dialog = {};
    dialog.header.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME;
    g_register_dialog_open = true;
    const INT_PTR result =
        DialogBoxIndirectParamW(plugin_instance(), &dialog.header,
                                g_edit->get_host_app_window(), register_proc, 0);
    g_register_dialog_open = false;
    if (result < 0) {
        show_message(L"登録画面を開けませんでした。", MB_ICONERROR);
    } else if (result == TRUE) {
        refresh_list();
    }
}

void on_panel_command(int id) {
    try {
        switch (id) {
            case IDC_REFRESH: refresh_list(); break;
            case IDC_CREATE_PAGE: start_check(); break;
            case IDC_CHOOSE_DIR: choose_output_dir(); break;
            case IDC_REGISTER: show_register_dialog(); break;
            default: return;
        }
    } catch (...) {
        show_message(L"エラーが発生しました。", MB_ICONERROR);
    }
}

LRESULT CALLBACK panel_proc(HWND window, UINT message, WPARAM wparam,
                            LPARAM lparam) {
    switch (message) {
        case WM_SIZE:
        case WM_DPICHANGED_AFTERPARENT:
            if (g_list) layout_panel();
            return 0;
        case WM_COMMAND:
            if (HIWORD(wparam) == BN_CLICKED) {
                SetFocus(nullptr);  // AviUtl2のショートカットキーを妨げない
                on_panel_command(LOWORD(wparam));
            }
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            const HDC dc = reinterpret_cast<HDC>(wparam);
            SetTextColor(dc, style_color("Text", COLOR_WINDOWTEXT));
            SetBkColor(dc, style_color("Background", COLOR_WINDOW));
            return reinterpret_cast<LRESULT>(g_panel_brush);
        }
        case WM_ERASEBKGND: {
            RECT client = {};
            GetClientRect(window, &client);
            FillRect(reinterpret_cast<HDC>(wparam), &client, g_panel_brush);
            return 1;
        }
        case WM_DESTROY:
            g_panel = g_list = g_path_label = g_count_label = nullptr;
            if (g_panel_font) DeleteObject(g_panel_font);
            g_panel_font = nullptr;
            g_panel_dpi = 0;
            return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

void create_panel(HOST_APP_TABLE* host) {
    const INITCOMMONCONTROLSEX controls = {sizeof(controls),
                                           ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    const COLORREF background = style_color("Background", COLOR_WINDOW);
    const COLORREF text = style_color("Text", COLOR_WINDOWTEXT);
    g_panel_brush = CreateSolidBrush(background);

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = panel_proc;
    wc.hInstance = plugin_instance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = PANEL_CLASS;
    RegisterClassExW(&wc);
    // 親ウィンドウなしではWS_CHILDにできないため、WS_POPUPで作成する
    g_panel = CreateWindowExW(0, PANEL_CLASS, PLUGIN_NAME,
                              WS_POPUP | WS_CLIPCHILDREN, 0, 0, 460, 320,
                              nullptr, nullptr, plugin_instance(), nullptr);
    if (!g_panel) return;

    const auto add = [](const wchar_t* type, const wchar_t* label, DWORD style,
                        int id) {
        return CreateWindowExW(
            0, type, label, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_panel,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            plugin_instance(), nullptr);
    };
    const HWND buttons[] = {
        add(L"BUTTON", L"一覧を更新", 0, IDC_REFRESH),
        add(L"BUTTON", L"確認ページを作成", 0, IDC_CREATE_PAGE),
        add(L"BUTTON", L"保存先を変更", 0, IDC_CHOOSE_DIR),
        add(L"BUTTON", L"IDを登録", 0, IDC_REGISTER)};
    g_path_label = add(L"STATIC", L"", SS_PATHELLIPSIS | SS_NOPREFIX, 0);
    g_count_label =
        add(L"STATIC", L"「一覧を更新」を押すとIDを表示します", SS_NOPREFIX, 0);
    g_list = add(WC_LISTVIEWW, L"",
                 WS_BORDER | LVS_REPORT | LVS_NOCOLUMNHEADER | LVS_SINGLESEL, 0);
    ListView_SetExtendedListViewStyle(
        g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(g_list, background);
    ListView_SetTextBkColor(g_list, background);
    ListView_SetTextColor(g_list, text);
    for (const int column : {0, 1}) {
        LVCOLUMNW info = {};
        info.mask = LVCF_WIDTH;
        info.cx = 100;
        ListView_InsertColumn(g_list, column, &info);
    }
    // 背景が暗い配色では、ボタンとスクロールバーも暗い見た目にする
    if (GetRValue(background) + GetGValue(background) + GetBValue(background) <
        128 * 3) {
        SetWindowTheme(g_list, L"DarkMode_Explorer", nullptr);
        for (const HWND button : buttons) {
            SetWindowTheme(button, L"DarkMode_Explorer", nullptr);
        }
    }
    load_settings();
    update_path_label();
    layout_panel();
    host->register_window_client(PLUGIN_NAME, g_panel);
}

void on_menu(void*) {
    on_panel_command(IDC_CREATE_PAGE);
}

}  // namespace

EXTERN_C __declspec(dllexport) DWORD RequiredVersion() {
    return REQUIRED_VERSION;
}

EXTERN_C __declspec(dllexport) void InitializeConfig(CONFIG_HANDLE* config) {
    g_config = config;
}

EXTERN_C __declspec(dllexport) COMMON_PLUGIN_TABLE* GetCommonPluginTable() {
    static COMMON_PLUGIN_TABLE table = {
        PLUGIN_NAME, L"プロジェクト内のニコニコのIDを確認するプラグイン"};
    return &table;
}

EXTERN_C __declspec(dllexport) void RegisterPlugin(HOST_APP_TABLE* host) {
    g_edit = host->create_edit_handle();
    host->register_edit_menu_param(MENU_NAME, nullptr, on_menu);
    create_panel(host);
}

EXTERN_C __declspec(dllexport) void UninitializePlugin() {
    if (g_cancel_event) SetEvent(g_cancel_event);
    if (g_worker.joinable()) g_worker.join();
    if (g_window) DestroyWindow(g_window);
    if (g_panel) DestroyWindow(g_panel);
    UnregisterClassW(WINDOW_CLASS, plugin_instance());
    UnregisterClassW(PANEL_CLASS, plugin_instance());
    if (g_panel_brush) DeleteObject(g_panel_brush);
    g_panel_brush = nullptr;
    if (g_cancel_event) CloseHandle(g_cancel_event);
    g_cancel_event = nullptr;
}
