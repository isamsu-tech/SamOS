# SamOS

SamOS 是為 **Metalio-E-INK4** 打造的繁體中文電子書閱讀器固件，
以 [RickyOS](https://github.com/chinoryunqin/RickyOS)（CrossMux／CrossPoint
衍生）為基礎二次開發，保留上游授權與出處標示（見 `LICENSE` 與 `licenses/`）。

目前版本：**v3.52**（`0.3.52-dev`）

## 設備

- Metalio-E-INK4：ESP32-S3、16 MB Flash、8 MB Octal PSRAM
- 3.97 吋電子紙，480×800 直式顯示（SSD1677）
- 觸控、實體按鍵、SD 卡、喇叭／麥克風、藍牙

## 功能

- 系統介面繁體中文（zh-TW）；書籍簡體／繁體／英文內容皆可正確顯示
- 閱讀：EPUB／TXT 等格式、章節選擇與跳轉、書籤、橫直排、夜間模式、
  文字設定（字體／字號／行距）、簡繁顯示切換、閱讀觸控區域與自訂狀態欄
- 注音輸入（所有文字欄位，取代拼音）
- 字典與生詞本：中英雙向查詢、離線發音
- 書庫：清單顯示、類型徽章、書籍內建封面
- 音樂：本機播放、藍牙耳機（全手動連線）、網路電台
  （電台清單在 SD 卡 `samos/radio.tsv`，可自行編輯）
- 錄音、小智 AI 語音對話、數獨、番茄鐘、待辦事項、閱讀統計、計算機、桌布
- BLE 翻頁器
- WebDAV 手動同步閱讀進度（含與靜讀天下 `.po` 互通）
- 待機／關機畫面顯示台灣電子發票載具條碼（Code 39）
- 待機省電：閒置後斷開 WiFi 並關閉觸控，喚醒自動重連
- 無 OTA：更新以完整 merged 映像從 `0x0` 有線燒錄，不需 erase

執行期資料（字典、注音詞庫、發音包、生詞本等）放在 SD 卡 `samos/`
目錄，不在本倉庫內；燒錄固件不會動到 SD 卡資料。

## 建置

```bash
git submodule update --init   # freeink-sdk
git -C freeink-sdk apply ../patches/freeink-sdk-samos.patch
pio run -e metalio_eink4
```

`patches/freeink-sdk-samos.patch` 帶有 SamOS 對 freeink-sdk 子模組的修改
（SSD1677 LUT 驅動、音訊、電量計、板級設定），未套用時行為與 v3.52 不同。

## 授權與發布說明

- 本倉庫快照不含二進位資產（文件圖片、字體來源 TTF/OTF、測試 EPUB）、
  建置輸出（`.pio/`）與 `.github/workflows/`；建置所需的生成字體／圖示
  header 已包含。
- 網路電台 AAC 解碼使用 vendored Helix AAC（`src/sam/third_party/helix-aac/`），
  授權為 RealNetworks Public Source License（RPSL），**不是 MIT**；
  見 `licenses/samos/NOTICE-helix-aac.md`。
