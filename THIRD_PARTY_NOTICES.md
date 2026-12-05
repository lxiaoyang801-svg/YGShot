# Third-Party Notices

YGShot references or integrates the following open-source projects and components:

## 1. MrTangLuyao/sniplite (MIT License)
- Repository: https://github.com/MrTangLuyao/sniplite
- Used for: PP-OCRv6 Tiny ONNX inference pipeline (SSE2 preprocessing, DBNet connected-component box extraction, multi-threaded line recognition, geometric table reconstruction), 8-strip rare-hash scrolling long screenshot stitching (`scroll.c`), borderless auto-closing OCR panel (`ocr_ui.c`), and PE Overlay self-extracting ZIP design.
- License: MIT License

## 2. ONNX Runtime (MIT License)
- Repository: https://github.com/microsoft/onnxruntime
- Used for: Local CPU neural network inference (`onnxruntime.dll`).
- License: MIT License

## 3. PaddleOCR / PP-OCRv6 Tiny Models (Apache License 2.0)
- Repository: https://github.com/PaddlePaddle/PaddleOCR
- Used for: Offline Chinese/English text detection and recognition models (`PP-OCRv6_det_tiny.onnx`, `PP-OCRv6_rec_tiny.onnx`).
- License: Apache License 2.0

## 4. CM-idea/SnowAir (Apache License 2.0)
- Repository: https://github.com/CM-idea/SnowAir
- Used for: Offline machine translation workflow design, language script detection, and auto-direction switching (`TranslateLangs`).
- License: Apache License 2.0

## 5. Bergamot Translator & BergamotTranslatorSharp (MPL-2.0 / MIT)
- Repositories: https://github.com/browsermt/bergamot-translator, https://github.com/Freeesia/BergamotTranslatorSharp
- Used for: Local CPU neural machine translation dynamic library (`bergamot.dll`).
- License: MPL-2.0 / MIT

## 6. Mozilla Firefox Translations INT8 Models (CC-BY-4.0 / MPL-2.0)
- Source: Mozilla Firefox Translations Data (`moz-fx-translations-data--303e-prod-translations-data`)
- Used for: Offline Chinese↔English (`zh-en`, `en-zh`) INT8 quantized translation models, lexical shortlists, and SentencePiece vocabularies.

## 7. dlbeer/quirc (ISC License)
- Repository: https://github.com/dlbeer/quirc
- Used for: Embedded offline QR code recognition (`third_party/quirc/`).
- License: ISC License
