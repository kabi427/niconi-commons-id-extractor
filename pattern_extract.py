"""AviUtl2のaup2ファイルからニコニコのID(nc / im / sm + 数字)を抽出する。"""
import re
import sys
import tkinter as tk
from tkinter import filedialog


def extract_patterns():
    """選択されたaup2ファイルからIDを抽出し、重複を除いて表示する。"""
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

    # 「nc数字」「im数字」「sm数字」にマッチする正規表現(数字は半角のみ)
    # 前後が英数字の場合は別の単語の一部とみなして除外(「_」「-」「.」等の区切りは可)
    pattern = r'(?<![A-Za-z0-9])(?:nc|im|sm)[0-9]+(?![A-Za-z0-9])'

    # すべてのパターンを抽出
    matches = re.findall(pattern, content)

    # set型に変換して重複を除外し、接頭辞・数値の順でソート
    unique_matches = sorted(set(matches), key=lambda m: (m[:2], int(m[2:])))

    # 結果を表示
    if unique_matches:
        print("\n--- 抽出結果 ---")
        print("\n".join(unique_matches))
    else:
        print("該当するパターンは見つかりませんでした。")


if __name__ == "__main__":
    extract_patterns()
