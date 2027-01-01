import tkinter as tk
from tkinter import filedialog
import re

def extract_patterns():
    # Tkinterのルートウィンドウを非表示に設定
    root = tk.Tk()
    root.withdraw()

    # ファイル選択ダイアログを表示
    file_path = filedialog.askopenfilename(
        title="ファイルを選択してください",
        filetypes=[("All files", "*.*")]
    )

    # ファイルが選択されなかった場合は終了
    if not file_path:
        print("ファイルが選択されませんでした。")
        return

    try:
        with open(file_path, 'r', encoding='utf-8') as file:
            content = file.read()

        # 「nc数字」または「im数字」にマッチする正規表現
        # \d+ は1文字以上の数字にマッチします
        pattern = r'(nc\d+|im\d+)'
        
        # すべてのパターンを抽出
        matches = re.findall(pattern, content)

        # set型に変換して重複を除外し、ソートして整形
        unique_matches = sorted(set(matches))

        # 結果を表示
        if unique_matches:
            print("\n--- 抽出結果 ---")
            print("\n".join(unique_matches))
        else:
            print("該当するパターンは見つかりませんでした。")

    except Exception as e:
        print(f"エラーが発生しました: {e}")

if __name__ == "__main__":
    extract_patterns()