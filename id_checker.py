"""抽出したIDをニコニ・コモンズに照会し、確認用のHTMLを作成する。"""
import html
import http.client
import tempfile
import time
import urllib.error
import urllib.request
import webbrowser
from html.parser import HTMLParser
from pathlib import Path

WORK_URL = "https://commons.nicovideo.jp/works/{}"
OUTPUT_PATH = Path(tempfile.gettempdir()) / "niconico_id_check.html"
TIMEOUT_SECONDS = 10
INTERVAL_SECONDS = 1

FOUND = "確認済み"
NOT_FOUND = "見つからない"
FAILED = "取得失敗"
STATUS_CLASSES = {FOUND: "found", NOT_FOUND: "missing", FAILED: "failed"}

PAGE_TEMPLATE = """<!DOCTYPE html>
<html lang="ja">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="referrer" content="no-referrer">
<title>ID確認結果</title>
<style>
:root {{ color-scheme: light dark; }}
body {{ font-family: "Yu Gothic UI", Meiryo, sans-serif; margin: 2rem; }}
table {{ border-collapse: collapse; width: 100%; }}
th, td {{ border-bottom: 1px solid #8886; padding: .6rem; text-align: left; }}
td {{ overflow-wrap: anywhere; }}
th, .id, .status {{ white-space: nowrap; }}
img {{ display: block; width: 160px; height: 90px; object-fit: contain; }}
ul {{ margin: 0; padding-left: 1.2rem; max-height: 8rem; overflow: auto; }}
.actions {{ position: sticky; top: 0; padding: .6rem 0; background: Canvas; }}
button {{ font: inherit; padding: .4rem 1rem; }}
input {{ width: 1.2rem; height: 1.2rem; }}
.status {{ font-weight: bold; }}
.found {{ color: light-dark(#17713a, #6fd692); }}
.missing {{ color: light-dark(#b3261e, #ff9b93); }}
.failed {{ color: light-dark(#8a5300, #f0b65c); }}
</style>
</head>
<body>
<h1>ID確認結果</h1>
<p>{summary}</p>
<p>タイトル・サムネイルと抽出元を見比べて、意図した素材か確認してください。</p>
<p>使用していないものはチェックを外すと、コピーの対象外になります。</p>
<p class="actions"><button type="button" id="copy"></button>
<span id="message" role="status"></span></p>
<table>
<thead><tr><th><input type="checkbox" id="all" autocomplete="off"
aria-label="すべて選択"></th><th>サムネイル</th><th>ID</th><th>タイトル</th><th>抽出元</th>
<th>状態</th></tr></thead>
<tbody>
{rows}
</tbody>
</table>
<script>
const all = document.getElementById("all");
const copy = document.getElementById("copy");
const message = document.getElementById("message");
const items = [...document.querySelectorAll("tbody input")];
const selected = () => items.filter(item => item.checked);
function update() {{
  const count = selected().length;
  copy.textContent = `選択した${{count}}件のIDをコピー`;
  copy.disabled = count === 0;
  all.checked = count === items.length;
  all.indeterminate = count > 0 && count < items.length;
  message.textContent = "";
}}
all.addEventListener("change", () => {{
  items.forEach(item => {{ item.checked = all.checked; }});
  update();
}});
items.forEach(item => item.addEventListener("change", update));
copy.addEventListener("click", async () => {{
  const ids = selected().map(item => item.value);
  try {{
    await navigator.clipboard.writeText(ids.join("\\n"));
    message.textContent = `${{ids.length}}件コピーしました`;
  }} catch {{
    message.textContent = "コピーできませんでした";
  }}
}});
update();
</script>
</body>
</html>
"""


class OgpParser(HTMLParser):
    """HTMLからOGP(og:title など)の値を集める。"""

    def __init__(self):
        super().__init__()
        self.values = {}

    def handle_starttag(self, tag, attrs):
        """metaタグのOGPを記録する。"""
        attributes = dict(attrs)
        name = attributes.get("property") or ""
        if tag == "meta" and name.startswith("og:"):
            self.values[name] = attributes.get("content") or ""


def fetch_work(work_id):
    """IDを照会し、(状態, タイトル, サムネイルURL) を返す。"""
    request = urllib.request.Request(
        WORK_URL.format(work_id), headers={"User-Agent": "Mozilla/5.0"}
    )
    try:
        with urllib.request.urlopen(
            request, timeout=TIMEOUT_SECONDS
        ) as response:
            body = response.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as e:
        return (NOT_FOUND if e.code == 404 else FAILED), "", ""
    except (OSError, http.client.HTTPException):
        return FAILED, "", ""

    parser = OgpParser()
    parser.feed(body)
    title = parser.values.get("og:title", "")
    image = parser.values.get("og:image", "")
    if not title:
        return FAILED, "", ""
    return FOUND, title, image if image.startswith("https://") else ""


def build_row(work_id, sources, work):
    """1件分の表の行を作る。"""
    status, title, image = work
    thumbnail = (
        f'<img src="{html.escape(image)}" alt="" loading="lazy">'
        if image else "-"
    )
    items = "".join(f"<li>{html.escape(source)}</li>" for source in sources)
    checked = " checked" if status == FOUND else ""
    return (
        f'<tr><td><input type="checkbox" value="{work_id}" autocomplete="off" '
        f'aria-label="{work_id}を選択"{checked}></td>'
        f"<td>{thumbnail}</td>"
        f'<td class="id"><a href="{WORK_URL.format(work_id)}" '
        f'target="_blank" rel="noopener">{work_id}</a></td>'
        f"<td>{html.escape(title) or '-'}</td>"
        f"<td><ul>{items}</ul></td>"
        f'<td class="status {STATUS_CLASSES[status]}">{status}</td></tr>'
    )


def show_check_page(id_sources):
    """{ID: 抽出元のリスト} を照会し、結果をブラウザーで表示する。"""
    counts = dict.fromkeys(STATUS_CLASSES, 0)
    rows = []
    print("\n--- ニコニ・コモンズに照会中 ---")
    for index, (work_id, sources) in enumerate(id_sources.items()):
        if index:
            # サーバーに負荷をかけないよう間隔を空ける
            time.sleep(INTERVAL_SECONDS)
        work = fetch_work(work_id)
        counts[work[0]] += 1
        rows.append(build_row(work_id, sources, work))
        print(f"[{index + 1}/{len(id_sources)}] {work_id}: {work[0]}")

    summary = " / ".join(f"{name}: {n}件" for name, n in counts.items())
    OUTPUT_PATH.write_text(
        PAGE_TEMPLATE.format(summary=summary, rows="\n".join(rows)),
        encoding="utf-8"
    )
    print(f"確認ページ: {OUTPUT_PATH}")
    webbrowser.open(OUTPUT_PATH.as_uri())
