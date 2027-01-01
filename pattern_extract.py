"""AviUtl2のaup2ファイルからニコニコのID(nc / im / sm + 数字)を抽出する。"""
import atexit
import ntpath
import re
import sys
import tkinter as tk
from tkinter import filedialog

from id_checker import show_check_page

# 「nc数字」「im数字」「sm数字」にマッチする正規表現(数字は半角のみ)
# 前後が英数字の場合は別の単語の一部とみなして除外(「_」「-」「.」等の区切りは可)
ID_PATTERN = re.compile(
    r'(?<![A-Za-z0-9])(?:nc|im|sm)[0-9]+(?![A-Za-z0-9])'
)
# 「ファイル=C:\...」や「ファイル=\\server\...」のようなパスの行
PATH_LINE_PATTERN = re.compile(r'[^=]*=(?:[A-Za-z]:[\\/]|\\\\)')


def find_ids(content):
    """IDを抽出し、{ID: 抽出元のリスト} を接頭辞・数値の順で返す。

    抽出元はファイル名とし、ファイル名以外から拾ったIDは行の内容とする。
    """
    id_sources = {}
    for line in content.splitlines():
        file_name = ""
        if PATH_LINE_PATTERN.match(line):
            file_name = ntpath.basename(line)
        ids_in_name = ID_PATTERN.findall(file_name)
        for work_id in ID_PATTERN.findall(line):
            source = file_name if work_id in ids_in_name else line.strip()
            sources = id_sources.setdefault(work_id, [])
            if source not in sources:
                sources.append(source)
    return dict(sorted(
        id_sources.items(), key=lambda item: (item[0][:2], int(item[0][2:]))
    ))


def extract_patterns():
    """選択されたaup2ファイルからIDを抽出し、一覧と確認ページを表示する。"""
    # Tkinterのルートウィンドウを非表示に設定
    root = tk.Tk()
    root.withdraw()

    # ファイル選択ダイアログを表示
    file_path = filedialog.askopenfilename(
        title="aup2ファイルを選択してください",
        filetypes=[("AviUtl2 プロジェクト", "*.aup2")]
    )
    root.destroy()

    # ファイルが選択されなかった場合は終了
    if not file_path:
        print("ファイルが選択されませんでした。")
        return

    try:
        try:
            with open(file_path, 'r', encoding='utf-8') as file:
                content = file.read()
        except UnicodeDecodeError:
            # UTF-8で読めない場合はShift_JIS(Windows拡張のcp932)で読み直す
            with open(file_path, 'r', encoding='cp932') as file:
                content = file.read()
    except (OSError, UnicodeDecodeError) as e:
        sys.exit(f"エラーが発生しました: {e}")

    id_sources = find_ids(content)

    # 結果を表示
    if id_sources:
        print("\n--- 抽出結果 ---")
        print("\n".join(id_sources))
        try:
            show_check_page(id_sources)
        except OSError as e:
            sys.exit(f"確認ページを作成できませんでした: {e}")
    else:
        print("該当するパターンは見つかりませんでした。")


if __name__ == "__main__":
    if getattr(sys, "frozen", False):
        # EXE版は終了時に画面が閉じるため、結果を読めるよう入力を待つ
        atexit.register(input, "\nEnterキーを押すと終了します。")
    extract_patterns()
