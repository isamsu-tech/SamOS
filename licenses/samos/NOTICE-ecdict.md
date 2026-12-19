# ECDICT 英漢字典資料聲明 / ECDICT data notice

## 來源 / Source

- 專案：ECDICT — https://github.com/skywind3000/ECDICT
- 資料檔：`ecdict.csv`
  （https://raw.githubusercontent.com/skywind3000/ECDICT/master/ecdict.csv），
  於 2026-12-13 下載（66,009,548 bytes，
  SHA-256 d1ecbdf9ee2b920afb6f430ca6b6bb9f559588cf0dff86e04bd255f9390843cc）。
- 授權：MIT License，Copyright (c) 2025 Linwei，全文見
  `LICENSE-ECDICT.txt`（隨本資料包一併散布）。

## 本包的改作 / Modifications in this package

`dict/ecdict.bin`（KDICT001 v1 格式，50,512 條）由 `ecdict.csv` 篩選轉換而得：

- 詞目小寫化後符合 `^[a-z][a-z'-]*$` 且有中文釋義者，以
  min(正值 frq, 正值 bnc) 排名取前 50,000 詞，另強制納入 tag 含
  zk/gk/cet4/cet6/ielts/toefl 者（額外 512 條），去重後共 50,512 條。
- 音標欄為 `/IPA/`（`'` 改為 ˈ、ә 改為 ə）；詞性欄自釋義行首擷取；
  釋義多行以「；」串接，並以 OpenCC 簡轉繁表
  （`zhconvert/s2t_phrases.txt`、`s2t_chars.txt`，Apache-2.0，
  見 `licenses/OpenCC-LICENSE.txt`）轉為繁體中文。
- 欄位上限：詞目/音標 63 bytes、詞性 31 bytes、釋義 511 bytes
  （本批最長釋義 456 bytes，無截斷）。

## 權利鏈說明 / Rights-chain note

ECDICT 資料彙整自多個來源；上游以 MIT 授權釋出本資料集。本聲明僅記錄
來源與改作方式，保留上游權利鏈說明；原始來源若有各自的權利主張，
不因本包的轉換而消滅。本說明不是法律意見，使用或再散布前請自行
確認上游授權與原始來源條款。

ECDICT aggregates data from multiple sources and is released upstream
under the MIT License (see `LICENSE-ECDICT.txt`). This notice records
provenance and modifications only and preserves the upstream
rights-chain explanation; it is not legal advice.
