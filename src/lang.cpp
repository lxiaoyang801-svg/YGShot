#include "lang.h"

namespace yg {

namespace {

constexpr const wchar_t* kLangCodes[LG_COUNT] = {
    L"zh-CN", L"zh-TW", L"en", L"ja", L"ko", L"fr", L"de", L"es"
};

constexpr const wchar_t* kLangNames[LG_COUNT] = {
    L"简体中文", L"繁體中文", L"English", L"日本語", L"한국어", L"Français", L"Deutsch", L"Español"
};

// 按 StrId 顺序排列的 8 语种表（索引 0..7 对应 LG_ZH_CN..LG_ES）
constexpr const wchar_t* kStrings[][LG_COUNT] = {
    // AppName
    { L"YGShot", L"YGShot", L"YGShot", L"YGShot", L"YGShot", L"YGShot", L"YGShot", L"YGShot" },
    // SettingsCenter
    { L"设置中心", L"設定中心", L"Settings", L"設定", L"설정", L"Paramètres", L"Einstellungen", L"Ajustes" },
    // SettingsTitle
    { L"YGShot - 设置", L"YGShot - 設定", L"YGShot - Settings", L"YGShot - 設定", L"YGShot - 설정", L"YGShot - Paramètres", L"YGShot - Einstellungen", L"YGShot - Ajustes" },
    // TrayCapture
    { L"截图", L"截圖", L"Capture", L"キャプチャ", L"캡처", L"Capture", L"Aufnahme", L"Capturar" },
    // TrayCanvas
    { L"画布", L"畫布", L"Canvas", L"キャンバス", L"캔버스", L"Tableau", L"Leinwand", L"Lienzo" },
    // TrayPinClipboard
    { L"贴图剪切板", L"貼圖剪貼簿", L"Pin Clipboard", L"クリップボードを固定", L"클립보드 고정", L"Épingler presse-papiers", L"Zwischenablage anheften", L"Fijar portapapeles" },
    // TrayCollection
    { L"截图收藏夹", L"截圖收藏夾", L"Screenshot Gallery", L"スクリーンショット集", L"스크린샷 보관함", L"Galerie de captures", L"Screenshot-Sammlung", L"Galería de capturas" },
    // TrayHidePins
    { L"隐藏所有贴图", L"隱藏所有貼圖", L"Hide All Pins", L"すべての固定画像を隠す", L"모든 고정 숨기기", L"Masquer les épingles", L"Alle Pins ausblenden", L"Ocultar fijados" },
    // TrayShowPins
    { L"显示所有贴图", L"顯示所有貼圖", L"Show All Pins", L"すべての固定画像を表示", L"모든 고정 표시", L"Afficher les épingles", L"Alle Pins anzeigen", L"Mostrar fijados" },
    // TrayUnthroughPins
    { L"取消所有贴图鼠标穿透", L"取消所有貼圖滑鼠穿透", L"Disable Pin Click-Through", L"クリック透過を解除", L"클릭 통과 해제", L"Désactiver clic traversant", L"Durchklicken deaktivieren", L"Desactivar clic transparente" },
    // TrayCloseAllPins
    { L"关闭所有贴图", L"關閉所有貼圖", L"Close All Pins", L"すべての固定画像を閉じる", L"모든 고정 닫기", L"Fermer les épingles", L"Alle Pins schließen", L"Cerrar fijados" },
    // TraySettings
    { L"设置", L"設定", L"Settings", L"設定", L"설정", L"Paramètres", L"Einstellungen", L"Ajustes" },
    // TrayExit
    { L"退出", L"結束", L"Exit", L"終了", L"종료", L"Quitter", L"Beenden", L"Salir" },
    // TrayTipFmt
    { L"YGShot (%s 截图 / %s 画布 / %s 录屏)", L"YGShot (%s 截圖 / %s 畫布 / %s 錄影)", L"YGShot (%s Capture / %s Canvas / %s Record)", L"YGShot (%s 撮影 / %s 画布 / %s 録画)", L"YGShot (%s 캡처 / %s 캔버스 / %s 녹화)", L"YGShot (%s Capture / %s Tableau / %s Enreg.)", L"YGShot (%s Aufnahme / %s Leinwand / %s Video)", L"YGShot (%s Captura / %s Lienzo / %s Grabar)" },
    // HotkeyBusyCapture
    { L"截图快捷键 %s 已被其他程序占用，可在设置中修改或双击托盘截图", L"截圖快速鍵 %s 已被其他程式佔用，可在設定中修改或雙擊匣圖示截圖", L"Capture hotkey %s is already in use. Change it in Settings or double-click the tray icon.", L"キャプチャショートカット %s は使用中です。設定で変更できます。", L"캡처 단축키 %s 이(가) 이미 사용 중입니다. 설정에서 변경하세요.", L"Le raccourci %s est déjà utilisé. Modifiez-le dans les paramètres.", L"Tastenkürzel %s wird bereits verwendet. In Einstellungen ändern.", L"El atajo %s ya está en uso. Cámbielo en Ajustes." },
    // HotkeyBusyCanvas
    { L"画布快捷键 %s 已被其他程序占用，可在设置中修改", L"畫布快速鍵 %s 已被其他程式佔用，可在設定中修改", L"Canvas hotkey %s is already in use. Change it in Settings.", L"キャンバスショートカット %s は使用中です。設定で変更できます。", L"캔버스 단축키 %s 이(가) 이미 사용 중입니다. 설정에서 변경하세요.", L"Le raccourci tableau %s est déjà utilisé.", L"Leinwand-Tastenkürzel %s wird bereits verwendet.", L"El atajo de lienzo %s ya está en uso." },

    // NavGeneral
    { L"常规", L"一般", L"General", L"一般", L"일반", L"Général", L"Allgemein", L"General" },
    // NavHotkeys
    { L"快捷键", L"快速鍵", L"Hotkeys", L"ショートカット", L"단축키", L"Raccourcis", L"Tastenkürzel", L"Atajos" },
    // NavCollection
    { L"截图收藏夹", L"截圖收藏夾", L"Gallery", L"コレクション", L"보관함", L"Galerie", L"Sammlung", L"Galería" },
    // NavAbout
    { L"关于", L"關於", L"About", L"情報", L"정보", L"À propos", L"Über", L"Acerca de" },

    // SecGeneral
    { L"常规设置", L"一般設定", L"General Settings", L"一般設定", L"일반 설정", L"Paramètres généraux", L"Allgemeine Einstellungen", L"Ajustes generales" },
    // OptAutoStart
    { L"开机自动启动", L"開機自動啟動", L"Launch at Startup", L"Windows 起動時に実行", L"Windows 시작 시 실행", L"Lancer au démarrage", L"Mit Windows starten", L"Iniciar con Windows" },
    // OptAutoStartDesc
    { L"登录 Windows 时自动在后台静默运行并驻留托盘", L"登入 Windows 時自動在背景靜默執行並駐留系統匣", L"Start silently in the system tray when signing in to Windows", L"Windows ログイン時にトレイへ常駐起動します", L"Windows 로그인 시 트레이에서 자동 실행합니다", L"Démarrer silencieusement dans la barre d'état à la connexion", L"Beim Anmelden unauffällig im Infobereich starten", L"Iniciar silenciosamente en la bandeja al iniciar sesión" },
    // OptLanguage
    { L"界面语言", L"介面語言", L"Language", L"表示言語", L"표시 언어", L"Langue", L"Sprache", L"Idioma" },
    // OptLanguageDesc
    { L"切换托盘菜单与设置界面的显示语言，选择后立即生效", L"切換系統匣選單與設定介面的顯示語言，選擇後立即生效", L"Switch display language immediately for tray menu and settings", L"トレイメニューと設定画面の言語を即座に切り替えます", L"트레이 메뉴 및 설정 창의 표시 언어를 즉시 전환합니다", L"Changer immédiatement la langue de l'interface", L"Anzeigesprache sofort umschalten", L"Cambiar el idioma de la interfaz inmediatamente" },
    // OptAutoSaveCollection
    { L"截图自动保存到收藏夹", L"截圖自動儲存至收藏夾", L"Auto-Save to Gallery", L"コレクションへ自動保存", L"보관함에 자동 저장", L"Enregistrer dans la galerie", L"Automatisch in Sammlung speichern", L"Guardar en galería automáticamente" },
    // OptAutoSaveCollectionDesc
    { L"截图或长截图完成后自动归档到截图收藏夹，方便随时查找与复用", L"截圖或長截圖完成後自動歸檔至截圖收藏夾，方便隨時查找與複用", L"Automatically archive completed screenshots to the gallery for quick reuse", L"キャプチャ完了時に自動でコレクションへ保存します", L"캡처 완료 시 스크린샷 보관함에 자동으로 저장합니다", L"Archiver automatiquement les captures terminées dans la galerie", L"Abgeschlossene Screenshots automatisch in der Sammlung archivieren", L"Archivar automáticamente las capturas en la galería" },
    // LangAutoFmt
    { L"自动 (%s)", L"自動 (%s)", L"Auto (%s)", L"自動 (%s)", L"자동 (%s)", L"Auto (%s)", L"Automatisch (%s)", L"Automático (%s)" },

    // SecHotkeys
    { L"全局快捷键", L"全域快速鍵", L"Global Hotkeys", L"グローバルショートカット", L"전역 단축키", L"Raccourcis globaux", L"Globale Tastenkürzel", L"Atajos globales" },
    // OptHkCapture
    { L"区域截图", L"區域截圖", L"Region Capture", L"範囲キャプチャ", L"영역 캡처", L"Capture de zone", L"Bereichsaufnahme", L"Captura de región" },
    // OptHkCaptureDesc
    { L"点击右侧按键框后直接按下新的组合键，Esc 取消", L"點擊右側按鍵框後直接按下新的組合鍵，Esc 取消", L"Click the box and press a new key combination (Esc to cancel)", L"右の欄をクリックして新しいキーを押してください（Esc でキャンセル）", L"오른쪽 상자를 클릭하고 새 단축키를 누르세요 (Esc 취소)", L"Cliquez et appuyez sur le nouveau raccourci (Échap pour annuler)", L"Klicken und neue Tastenkombination drücken (Esc zum Abbrechen)", L"Haga clic y pulse el nuevo atajo (Esc para cancelar)" },
    // OptHkCanvas
    { L"演示画布", L"演示畫布", L"Presentation Canvas", L"プレゼンキャンバス", L"프레젠테이션 캔버스", L"Tableau de présentation", L"Präsentationsleinwand", L"Lienzo de presentación" },
    // OptHkCanvasDesc
    { L"随时呼出或退出全屏透明标注画布，Esc 取消录制", L"隨時呼出或結束全螢幕透明標註畫布，Esc 取消錄製", L"Toggle fullscreen annotation canvas anytime (Esc to cancel)", L"全画面注釈キャンバスをいつでも切り替えます", L"전체 화면 주석 캔버스를 언제든 전환합니다", L"Activer/désactiver le tableau d'annotation plein écran", L"Vollbild-Anmerkungsleinwand jederzeit umschalten", L"Alternar el lienzo de anotación en pantalla completa" },
    // HkPressKey
    { L"请按下快捷键...", L"請按下快速鍵...", L"Press shortcut...", L"キーを押してください...", L"단축키를 누르세요...", L"Appuyez sur une touche...", L"Tasten drücken...", L"Pulse un atajo..." },
    // HkNone
    { L"未设置", L"未設定", L"Not set", L"未設定", L"미설정", L"Non défini", L"Nicht festgelegt", L"Sin definir" },
    // HkActive
    { L"已生效", L"已生效", L"Active", L"有効", L"사용 가능", L"Actif", L"Aktiv", L"Activo" },
    // HkConflict
    { L"已被占用", L"已被佔用", L"In use", L"競合中", L"충돌됨", L"Occupé", L"Belegt", L"En uso" },
    // BtnReset
    { L"重置", L"重設", L"Reset", L"リセット", L"초기화", L"Réinit.", L"Zurücksetzen", L"Restablecer" },
    // BtnResetAll
    { L"恢复默认快捷键", L"恢復預設快速鍵", L"Reset Default Hotkeys", L"既定のショートカットに戻す", L"기본 단축키 복원", L"Réinitialiser les raccourcis", L"Standard-Kürzel wiederherstellen", L"Restablecer atajos predeterminados" },

    // TabAll
    { L"全部", L"全部", L"All", L"すべて", L"전체", L"Tout", L"Alle", L"Todo" },
    // TabToday
    { L"今天", L"今天", L"Today", L"今日", L"오늘", L"Aujourd'hui", L"Heute", L"Hoy" },
    // Tab7Days
    { L"近7天", L"近7天", L"7 Days", L"7日間", L"최근 7일", L"7 jours", L"7 Tage", L"7 días" },
    // Tab30Days
    { L"近30天", L"近30天", L"30 Days", L"30日間", L"최근 30일", L"30 jours", L"30 Tage", L"30 días" },
    // SearchPlaceholder
    { L"搜索文件名或标签...", L"搜尋檔案名或標籤...", L"Search filename or tags...", L"ファイル名・タグで検索...", L"파일 이름 또는 태그 검색...", L"Rechercher par nom ou tag...", L"Nach Dateiname oder Tag suchen...", L"Buscar por nombre o etiqueta..." },
    // CollectionEmpty
    { L"暂无截图收藏记录", L"暫無截圖收藏紀錄", L"No screenshots yet", L"スクリーンショットはまだありません", L"저장된 스크린샷이 없습니다", L"Aucune capture pour le moment", L"Noch keine Screenshots vorhanden", L"Aún no hay capturas" },
    // CollectionNoMatch
    { L"没有找到匹配的截图", L"沒有找到符合條件的截圖", L"No matching screenshots", L"一致する項目がありません", L"일치하는 스크린샷이 없습니다", L"Aucune capture correspondante", L"Keine passenden Screenshots", L"No se encontraron capturas" },
    // ActCopy
    { L"复制", L"複製", L"Copy", L"コピー", L"복사", L"Copier", L"Kopieren", L"Copiar" },
    // ActPin
    { L"贴图", L"貼圖", L"Pin", L"固定", L"고정", L"Épingler", L"Anheften", L"Fijar" },
    // ActGroup
    { L"分组", L"分組", L"Group", L"グループ", L"그룹", L"Groupe", L"Gruppe", L"Grupo" },
    // ActDelete
    { L"删除", L"刪除", L"Delete", L"削除", L"삭제", L"Supprimer", L"Löschen", L"Eliminar" },
    // CopiedToast
    { L"已复制", L"已複製", L"Copied", L"コピーしました", L"복사됨", L"Copié", L"Kopiert", L"Copiado" },
    // BtnOpenDir
    { L"打开目录", L"開啟目錄", L"Open Folder", L"フォルダを開く", L"폴더 열기", L"Ouvrir le dossier", L"Ordner öffnen", L"Abrir carpeta" },
    // BtnClearAll
    { L"清空收藏夹", L"清空收藏夾", L"Clear All", L"すべて削除", L"모두 비우기", L"Tout effacer", L"Alle löschen", L"Vaciar todo" },
    // ConfirmClearAll
    { L"确定要清空全部截图收藏记录吗？此操作不可撤销。", L"確定要清空全部截圖收藏紀錄嗎？此操作無法復原。", L"Clear all saved screenshots? This cannot be undone.", L"すべてのスクリーンショットを削除しますか？元に戻せません。", L"모든 스크린샷을 삭제하시겠습니까? 되돌릴 수 없습니다.", L"Effacer toutes les captures enregistrées ? Action irréversible.", L"Alle gespeicherten Screenshots löschen? Nicht rückgängig machbar.", L"¿Vaciar todas las capturas guardadas? Esta acción no se puede deshacer." },
    // CountFmt
    { L"共 %zu 项", L"共 %zu 項", L"%zu items", L"全 %zu 件", L"총 %zu개", L"%zu éléments", L"%zu Einträge", L"%zu elementos" },

    // GroupShots
    { L"截图", L"截圖", L"Shots", L"スクショ", L"스크린샷", L"Captures", L"Shots", L"Capturas" },
    // GroupLongShots
    { L"长截图", L"長截圖", L"Scroll", L"長画像", L"긴 캡처", L"Défilement", L"Langbild", L"Desplaz." },
    // GroupEmptyHint
    { L"暂无自定义分组", L"暫無自訂分組", L"No groups yet", L"グループがありません", L"그룹이 없습니다", L"Aucun groupe", L"Noch keine Gruppen", L"Sin grupos aún" },
    // GroupNone
    { L"移出分组", L"移出分組", L"Remove from Group", L"グループから外す", L"그룹에서 제거", L"Retirer du groupe", L"Aus Gruppe entfernen", L"Quitar del grupo" },
    // GroupRename
    { L"重命名分组...", L"重新命名分組...", L"Rename Group...", L"グループ名を変更...", L"그룹 이름 변경...", L"Renommer...", L"Umbenennen...", L"Renombrar..." },
    // GroupDelete
    { L"删除分组", L"刪除分組", L"Delete Group", L"グループを削除", L"그룹 삭제", L"Supprimer le groupe", L"Gruppe löschen", L"Eliminar grupo" },
    // GroupPromptNew
    { L"输入新分组名称", L"輸入新分組名稱", L"Enter new group name", L"新しいグループ名を入力", L"새 그룹 이름 입력", L"Nom du nouveau groupe", L"Neuen Gruppennamen eingeben", L"Nombre del nuevo grupo" },
    // GroupPromptRename
    { L"重命名分组", L"重新命名分組", L"Rename group", L"グループ名を変更", L"그룹 이름 변경", L"Renommer le groupe", L"Gruppe umbenennen", L"Renombrar grupo" },
    // TagDialogTitle
    { L"自定义标签", L"自訂標籤", L"Custom Tags", L"カスタムタグ", L"사용자 지정 태그", L"Tags personnalisés", L"Eigene Tags", L"Etiquetas" },
    // TagInputHint
    { L"输入标签，按空格添加", L"輸入標籤，按空白鍵新增", L"Type tag, press Space", L"入力して Space で追加", L"입력 후 Space로 추가", L"Saisir + Espace", L"Tippen + Leertaste", L"Escribir + Espacio" },
    // TagLimitHint
    { L"已达 8 个上限，点击标签可移除", L"已達 8 個上限，點擊標籤可移除", L"Max 8 tags reached, click a tag to remove", L"上限8件です。クリックして削除できます", L"최대 8개 도달, 태그 클릭 시 삭제", L"Max 8 tags atteint, cliquez pour retirer", L"Max. 8 Tags erreicht, zum Entfernen klicken", L"Máx. 8 etiquetas, clic para quitar" },
    // BtnConfirm
    { L"确认", L"確認", L"Confirm", L"確定", L"확인", L"Confirmer", L"Bestätigen", L"Confirmar" },
    // BtnOk
    { L"确定", L"確定", L"OK", L"OK", L"확인", L"OK", L"OK", L"Aceptar" },
    // BtnCancel
    { L"取消", L"取消", L"Cancel", L"キャンセル", L"취소", L"Annuler", L"Abbrechen", L"Cancelar" },

    // ToolGroupShape
    { L"形状 (矩形 / 椭圆 / 三角形 / 直线 / 箭头 / 距离 / 角度)", L"形狀 (矩形 / 橢圓 / 三角形 / 直線 / 箭頭 / 距離 / 角度)", L"Shapes (Rect / Ellipse / Triangle / Line / Arrow / Distance / Angle)", L"図形 (四角 / 楕円 / 三角 / 直線 / 矢印 / 距離 / 角度)", L"도형 (사각형 / 타원 / 삼각형 / 직선 / 화살표 / 거리 / 각도)", L"Formes (Rect / Ellipse / Triangle / Ligne / Flèche / Distance / Angle)", L"Formen (Rechteck / Ellipse / Dreieck / Linie / Pfeil / Distanz / Winkel)", L"Formas (Rect / Elipse / Triángulo / Línea / Flecha / Distancia / Ángulo)" },
    // ToolGroupBrush
    { L"画笔 (画笔 / 荧光笔)", L"畫筆 (畫筆 / 螢光筆)", L"Brush (Pen / Highlighter)", L"ブラシ (ペン / マーカー)", L"브러시 (펜 / 형광펜)", L"Pinceau (Stylo / Surligneur)", L"Pinsel (Stift / Textmarker)", L"Pincel (Pluma / Resaltador)" },
    // ToolGroupMask
    { L"遮挡 (马赛克 / 高斯模糊 / 智能橡皮擦)", L"遮擋 (馬賽克 / 高斯模糊 / 智慧橡皮擦)", L"Redact (Mosaic / Blur / Smart Eraser)", L"隠し (モザイク / ぼかし / 消しゴム)", L"가리기 (모자이크 / 흐리게 / 스마트 지우개)", L"Masquer (Mosaïque / Flou / Gomme)", L"Verdecken (Mosaik / Weichzeichnen / Radierer)", L"Ocultar (Mosaico / Desenfoque / Borrador)" },
    // ToolMagnifier
    { L"放大镜", L"放大鏡", L"Magnifier", L"拡大鏡", L"돋보기", L"Loupe", L"Lupe", L"Lupa" },
    // ToolStep
    { L"序号标记", L"序號標記", L"Step Counter", L"連番マーカー", L"번호 표시", L"Numérotation", L"Schrittnummer", L"Numeración" },
    // ToolText
    { L"文字", L"文字", L"Text", L"テキスト", L"텍스트", L"Texte", L"Text", L"Texto" },
    // ToolRect
    { L"矩形", L"矩形", L"Rectangle", L"矩形", L"사각형", L"Rectangle", L"Rechteck", L"Rectángulo" },
    // ToolEllipse
    { L"椭圆", L"橢圓", L"Ellipse", L"楕円", L"타원", L"Ellipse", L"Ellipse", L"Elipse" },
    // ToolLine
    { L"直线", L"直線", L"Line", L"直線", L"직선", L"Ligne", L"Linie", L"Línea" },
    // ToolArrow
    { L"箭头", L"箭頭", L"Arrow", L"矢印", L"화살표", L"Flèche", L"Pfeil", L"Flecha" },
    // ToolPen
    { L"画笔", L"畫筆", L"Pen", L"ペン", L"펜", L"Stylo", L"Stift", L"Pluma" },
    // ToolHighlighter
    { L"荧光笔", L"螢光筆", L"Highlighter", L"マーカー", L"형광펜", L"Surligneur", L"Textmarker", L"Resaltador" },
    // ToolMosaic
    { L"马赛克", L"馬賽克", L"Mosaic", L"モザイク", L"모자이크", L"Mosaïque", L"Mosaik", L"Mosaico" },
    // ToolBlur
    { L"高斯模糊", L"高斯模糊", L"Gaussian Blur", L"ガウスぼかし", L"가우시안 흐림", L"Flou gaussien", L"Gaußscher Weichzeichner", L"Desenfoque gaussiano" },
    // ToolUndo
    { L"撤销 (Ctrl+Z)", L"復原 (Ctrl+Z)", L"Undo (Ctrl+Z)", L"元に戻す (Ctrl+Z)", L"실행 취소 (Ctrl+Z)", L"Annuler (Ctrl+Z)", L"Rückgängig (Strg+Z)", L"Deshacer (Ctrl+Z)" },
    // ToolRedo
    { L"重做", L"重做", L"Redo", L"やり直す", L"다시 실행", L"Rétablir", L"Wiederholen", L"Rehacer" },
    // ToolOcr
    { L"文字识别", L"文字辨識", L"OCR Text", L"文字認識 (OCR)", L"텍스트 인식 (OCR)", L"Reconnaissance (OCR)", L"Texterkennung (OCR)", L"Reconocer texto (OCR)" },
    // ToolTranslate
    { L"离线翻译", L"離線翻譯", L"Offline Translate", L"オフライン翻訳", L"오프라인 번역", L"Traduction hors ligne", L"Offline-Übersetzung", L"Traducir sin conexión" },
    // ToolQrScan
    { L"识别二维码", L"辨識 QR 碼", L"Scan QR Code", L"QRコード認識", L"QR 코드 스캔", L"Scanner code QR", L"QR-Code scannen", L"Escanear código QR" },
    // ToolScrollCapture
    { L"滚动长截图", L"捲動長截圖", L"Scrolling Capture", L"スクロール撮影", L"스크롤 캡처", L"Capture défilante", L"Scroll-Aufnahme", L"Captura con desplazamiento" },
    // ToolPin
    { L"贴图", L"貼圖", L"Pin to Screen", L"画面に固定", L"화면에 고정", L"Épingler", L"Anheften", L"Fijar en pantalla" },
    // ToolSave
    { L"保存", L"儲存", L"Save", L"保存", L"저장", L"Enregistrer", L"Speichern", L"Guardar" },
    // ToolExit
    { L"退出 (Esc)", L"結束 (Esc)", L"Exit (Esc)", L"終了 (Esc)", L"종료 (Esc)", L"Quitter (Échap)", L"Beenden (Esc)", L"Salir (Esc)" },
    // ToolCopyDone
    { L"复制完成 (Enter)", L"複製完成 (Enter)", L"Copy & Done (Enter)", L"コピーして完了 (Enter)", L"복사 후 완료 (Enter)", L"Copier et terminer (Entrée)", L"Kopieren & Fertig (Enter)", L"Copiar y terminar (Enter)" },
    // ToolSelectFont
    { L"选择字体", L"選擇字型", L"Choose Font", L"フォント選択", L"글꼴 선택", L"Choisir la police", L"Schriftart wählen", L"Elegir fuente" },
    // ToolBold
    { L"粗体", L"粗體", L"Bold", L"太字", L"굵게", L"Gras", L"Fett", L"Negrita" },
    // ToolItalic
    { L"斜体", L"斜體", L"Italic", L"斜体", L"기울임", L"Italique", L"Kursiv", L"Cursiva" },
    // ToolOutlineToggle
    { L"文字描边开关", L"文字描邊開關", L"Toggle Text Outline", L"文字の縁取り", L"텍스트 외곽선", L"Contour du texte", L"Textumriss umschalten", L"Contorno de texto" },
    // ToolCustomColor
    { L"自选颜色...", L"自訂顏色...", L"Custom Color...", L"カスタムカラー...", L"사용자 지정 색상...", L"Couleur personnalisée...", L"Benutzerdefinierte Farbe...", L"Color personalizado..." },
    // ToolOutlineCustomColor
    { L"自选描边颜色...", L"自訂描邊顏色...", L"Custom Outline Color...", L"縁取り色を選択...", L"외곽선 색상 선택...", L"Couleur de contour...", L"Umrissfarbe wählen...", L"Color de contorno..." },
    // ColRed
    { L"红色", L"紅色", L"Red", L"赤", L"빨강", L"Rouge", L"Rot", L"Rojo" },
    // ColOrange
    { L"橙色", L"橙色", L"Orange", L"オレンジ", L"주황", L"Orange", L"Orange", L"Naranja" },
    // ColGreen
    { L"绿色", L"綠色", L"Green", L"緑", L"초록", L"Vert", L"Grün", L"Verde" },
    // ColBlue
    { L"蓝色", L"藍色", L"Blue", L"青", L"파랑", L"Bleu", L"Blau", L"Azul" },
    // ColPurple
    { L"紫色", L"紫色", L"Purple", L"紫", L"보라", L"Violet", L"Lila", L"Morado" },
    // ColWhite
    { L"白色", L"白色", L"White", L"白", L"흰색", L"Blanc", L"Weiß", L"Blanco" },
    // ColBlack
    { L"黑色", L"黑色", L"Black", L"黒", L"검정", L"Noir", L"Schwarz", L"Negro" },
    // OColWhite
    { L"白色描边", L"白色描邊", L"White Outline", L"白の縁取り", L"흰색 외곽선", L"Contour blanc", L"Weißer Umriss", L"Contorno blanco" },
    // OColBlack
    { L"黑色描边", L"黑色描邊", L"Black Outline", L"黒の縁取り", L"검정 외곽선", L"Contour noir", L"Schwarzer Umriss", L"Contorno negro" },
    // OColRed
    { L"红色描边", L"紅色描邊", L"Red Outline", L"赤の縁取り", L"빨강 외곽선", L"Contour rouge", L"Roter Umriss", L"Contorno rojo" },
    // OColOrange
    { L"橙色描边", L"橙色描邊", L"Orange Outline", L"橙の縁取り", L"주황 외곽선", L"Contour orange", L"Oranger Umriss", L"Contorno naranja" },
    // OColGreen
    { L"绿色描边", L"綠色描邊", L"Green Outline", L"緑の縁取り", L"초록 외곽선", L"Contour vert", L"Grüner Umriss", L"Contorno verde" },
    // OColBlue
    { L"蓝色描边", L"藍色描邊", L"Blue Outline", L"青の縁取り", L"파랑 외곽선", L"Contour bleu", L"Blauer Umriss", L"Contorno azul" },
    // OColPurple
    { L"紫色描边", L"紫色描邊", L"Purple Outline", L"紫の縁取り", L"보라 외곽선", L"Contour violet", L"Lila Umriss", L"Contorno morado" },
    // LblOutline
    { L"描边", L"描邊", L"Edge", L"縁取", L"테두", L"Bord", L"Rand", L"Borde" },
    // LblOutlineShort
    { L"描", L"描", L"O", L"縁", L"외", L"O", L"O", L"O" },
    // LblAperture
    { L"光圈", L"光圈", L"Size", L"半径", L"크기", L"Taille", L"Größe", L"Radio" },
    // SliderFont
    { L"拖动调节字号 (12-120)", L"拖曳調整字級 (12-120)", L"Drag to adjust font size (12-120)", L"ドラッグで文字サイズ調整 (12-120)", L"드래그하여 글꼴 크기 조절 (12-120)", L"Glisser pour ajuster la taille (12-120)", L"Ziehen für Schriftgröße (12-120)", L"Arrastrar para tamaño de fuente (12-120)" },
    // SliderMask
    { L"拖动调节遮挡强度 (1-20)", L"拖曳調整遮擋強度 (1-20)", L"Drag to adjust blur/mosaic (1-20)", L"ドラッグで強度調整 (1-20)", L"드래그하여 가리기 강도 조절 (1-20)", L"Glisser pour l'intensité (1-20)", L"Ziehen für Stärke (1-20)", L"Arrastrar para intensidad (1-20)" },
    // SliderStroke
    { L"拖动调节粗细 (1-20)", L"拖曳調整粗細 (1-20)", L"Drag to adjust width (1-20)", L"ドラッグで太さ調整 (1-20)", L"드래그하여 굵기 조절 (1-20)", L"Glisser pour l'épaisseur (1-20)", L"Ziehen für Strichstärke (1-20)", L"Arrastrar para grosor (1-20)" },
    // SliderOutline
    { L"拖动调节描边粗细 (1-12)", L"拖曳調整描邊粗細 (1-12)", L"Drag to adjust outline width (1-12)", L"ドラッグで縁取り太さ調整 (1-12)", L"드래그하여 외곽선 굵기 조절 (1-12)", L"Glisser pour l'épaisseur du contour (1-12)", L"Ziehen für Umrissstärke (1-12)", L"Arrastrar para grosor de contorno (1-12)" },
    // SliderZoom
    { L"拖动调节放大倍率 (1.5x-8.0x)", L"拖曳調整放大倍率 (1.5x-8.0x)", L"Drag to adjust zoom (1.5x-8.0x)", L"ドラッグで倍率調整 (1.5x-8.0x)", L"드래그하여 확대 배율 조절 (1.5x-8.0x)", L"Glisser pour ajuster le zoom (1.5x-8.0x)", L"Ziehen für Zoomfaktor (1.5x-8.0x)", L"Arrastrar para ajustar zoom (1.5x-8.0x)" },
    // SliderSpot
    { L"拖动调节聚光灯光圈半径 (70-380)", L"拖曳調整聚光燈光圈半徑 (70-380)", L"Drag to adjust spotlight radius (70-380)", L"ドラッグでスポット半径調整 (70-380)", L"드래그하여 스포트라이트 반경 조절 (70-380)", L"Glisser pour le rayon du spot (70-380)", L"Ziehen für Spotlight-Radius (70-380)", L"Arrastrar para radio de foco (70-380)" },
    // SliderLaser
    { L"拖动调节激光笔粗细 (2-16)", L"拖曳調整雷射筆粗細 (2-16)", L"Drag to adjust laser width (2-16)", L"ドラッグでレーザー太さ調整 (2-16)", L"드래그하여 레이저 굵기 조절 (2-16)", L"Glisser pour la largeur du laser (2-16)", L"Ziehen für Laserstärke (2-16)", L"Arrastrar para grosor del láser (2-16)" },
    // SliderStep
    { L"拖动调节序号标记大小 (1-20)", L"拖曳調整序號標記大小 (1-20)", L"Drag to adjust step size (1-20)", L"ドラッグで連番サイズ調整 (1-20)", L"드래그하여 번호 크기 조절 (1-20)", L"Glisser pour la taille des numéros (1-20)", L"Ziehen für Nummerngröße (1-20)", L"Arrastrar para tamaño de paso (1-20)" },

    // GlyphOcr（图标文字：由「文」改「识/識」，避免误以为是文字输入；英/法/德/西 保留 OCR 缩写）
    { L"识", L"識", L"OCR", L"識", L"인", L"OCR", L"OCR", L"OCR" },
    // GlyphTranslate
    { L"译", L"譯", L"Tr", L"訳", L"역", L"Tr", L"Üb", L"Tr" },
    // GlyphQr
    { L"码", L"碼", L"QR", L"QR", L"QR", L"QR", L"QR", L"QR" },
    // GlyphScroll
    { L"长", L"長", L"Lg", L"長", L"장", L"Lg", L"Lg", L"Lg" },
    // GlyphPin
    { L"钉", L"釘", L"Pin", L"固", L"고", L"Pin", L"Pin", L"Pin" },
    // GlyphSave
    { L"存", L"存", L"Sv", L"保", L"저", L"Sv", L"Sp", L"Gd" },
    // MagColorCopyFmt
    { L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C复制]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C複製]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C Copy]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C コピー]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C 복사]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C Copier]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C Kopieren]", L"%d, %d  #%02X%02X%02X\nRGB(%d,%d,%d) [C Copiar]" },
    // StatusOcrBusy
    { L"正在本地 OCR 识别...", L"正在本機 OCR 辨識...", L"Running local OCR...", L"ローカルOCR認識中...", L"로컬 OCR 인식 중...", L"OCR local en cours...", L"Lokale OCR läuft...", L"Ejecutando OCR local..." },
    // StatusTransBusy
    { L"正在本地离线翻译...", L"正在本機離線翻譯...", L"Translating offline...", L"オフライン翻訳中...", L"오프라인 번역 중...", L"Traduction hors ligne...", L"Offline-Übersetzung...", L"Traduciendo sin conexión..." },
    // StatusOcrRunning
    { L"正在识别...", L"正在辨識...", L"Recognizing...", L"認識中...", L"인식 중...", L"Reconnaissance...", L"Erkennung läuft...", L"Reconociendo..." },
    // StatusTransRunning
    { L"正在识别并翻译...", L"正在辨識並翻譯...", L"Recognizing & translating...", L"認識・翻訳中...", L"인식 및 번역 중...", L"Reconnaissance et traduction...", L"Erkennen & Übersetzen...", L"Reconociendo y traduciendo..." },
    // ToastOcrCopied
    { L"已复制识别文本到剪贴板", L"已複製辨識文字到剪貼簿", L"Recognized text copied", L"認識テキストをコピーしました", L"인식된 텍스트를 복사했습니다", L"Texte reconnu copié", L"Erkannter Text kopiert", L"Texto reconocido copiado" },
    // ToastTransCopied
    { L"已复制译文到剪贴板", L"已複製譯文到剪貼簿", L"Translation copied", L"訳文をコピーしました", L"번역문이 복사되었습니다", L"Traduction copiée", L"Übersetzung kopiert", L"Traducción copiada" },
    // ToastNoQr
    { L"选区内未检测到二维码", L"選區內未偵測到 QR 碼", L"No QR code found in selection", L"選択範囲にQRコードが見つかりません", L"선택 영역에서 QR 코드를 찾지 못했습니다", L"Aucun code QR trouvé", L"Kein QR-Code gefunden", L"No se encontró código QR" },
    // ToastSelTooSmall
    { L"选区过小，请框选至少 32×32 区域", L"選區過小，請框選至少 32×32 區域", L"Selection too small (min 32×32)", L"選択範囲が小さすぎます (最小 32×32)", L"선택 영역이 너무 작습니다 (최소 32×32)", L"Sélection trop petite (min 32×32)", L"Auswahl zu klein (min. 32×32)", L"Selección muy pequeña (mín. 32×32)" },
    // ToastSavedFmt
    { L"已保存：%s", L"已儲存：%s", L"Saved: %s", L"保存しました：%s", L"저장됨: %s", L"Enregistré : %s", L"Gespeichert: %s", L"Guardado: %s" },
    // ToastCopiedFmt
    { L"已复制 %s", L"已複製 %s", L"Copied %s", L"コピー済み %s", L"복사됨 %s", L"Copié %s", L"Kopiert %s", L"Copiado %s" },
    // ErrInitD2D
    { L"初始化 Direct2D 图形接口失败", L"初始化 Direct2D 圖形介面失敗", L"Failed to initialize Direct2D", L"Direct2Dの初期化に失敗しました", L"Direct2D 초기화 실패", L"Échec d'initialisation de Direct2D", L"Direct2D-Initialisierung fehlgeschlagen", L"Error al iniciar Direct2D" },
    // ErrCaptureScreen
    { L"捕获屏幕画面失败，请重试", L"擷取螢幕畫面失敗，請重試", L"Failed to capture screen, please retry", L"画面キャプチャに失敗しました", L"화면 캡처에 실패했습니다", L"Échec de capture d'écran", L"Bildschirmaufnahme fehlgeschlagen", L"Error al capturar pantalla" },
    // ErrCreateOverlay
    { L"创建截图覆盖窗口失败", L"建立截圖覆蓋視窗失敗", L"Failed to create capture overlay", L"オーバーレイ作成に失敗しました", L"캡처 오버레이 생성 실패", L"Échec de création de l'overlay", L"Overlay-Fenster konnte nicht erstellt werden", L"Error al crear la superposición" },
    // ErrInitRenderTarget
    { L"初始化截图渲染目标失败", L"初始化截圖算繪目標失敗", L"Failed to initialize render target", L"レンダーターゲット初期化失敗", L"렌더 타깃 초기화 실패", L"Échec de la cible de rendu", L"Renderziel-Initialisierung fehlgeschlagen", L"Error al iniciar el destino de renderizado" },
    // ErrOcrFail
    { L"OCR 识别失败", L"OCR 辨識失敗", L"OCR failed", L"OCR認識に失敗しました", L"OCR 인식 실패", L"Échec de l'OCR", L"OCR fehlgeschlagen", L"Error en OCR" },
    // ErrNoTransText
    { L"未识别到可翻译的文字", L"未辨識到可翻譯的文字", L"No translatable text found", L"翻訳可能なテキストがありません", L"번역할 텍스트를 찾지 못했습니다", L"Aucun texte à traduire", L"Kein übersetzbarer Text gefunden", L"No hay texto para traducir" },
    // ErrTransFail
    { L"离线翻译失败", L"離線翻譯失敗", L"Offline translation failed", L"オフライン翻訳に失敗しました", L"오프라인 번역 실패", L"Échec de la traduction hors ligne", L"Offline-Übersetzung fehlgeschlagen", L"Error en traducción sin conexión" },
    // ErrTransMissing
    { L"缺少离线翻译依赖：请将 translate 文件夹放到程序同目录", L"缺少離線翻譯依賴：請將 translate 資料夾放到程式同目錄", L"Offline translate pack missing: put 'translate' folder next to YGShot.exe", L"翻訳パックが見つかりません：translate フォルダを EXE と同じ場所に置いてください", L"번역 팩 없음: translate 폴더를 프로그램과 같은 경로에 두세요", L"Module de traduction absent : placez le dossier translate près de YGShot.exe", L"Übersetzungspaket fehlt: Ordner 'translate' neben YGShot.exe ablegen", L"Falta paquete de traducción: coloque la carpeta translate junto a YGShot.exe" },

    // PresPass
    { L"鼠标穿透开关", L"滑鼠穿透開關", L"Click-Through Toggle", L"クリック透過切替", L"마우스 통과 전환", L"Clic traversant", L"Durchklicken umschalten", L"Clic transparente" },
    // PresLaser
    { L"激光笔开关", L"雷射筆開關", L"Laser Pointer Toggle", L"レーザー切替", L"레이저 포인터 전환", L"Pointeur laser", L"Laserpointer umschalten", L"Puntero láser" },
    // PresMagnifier
    { L"放大镜 (可拖动与调节倍率)", L"放大鏡 (可拖曳與調整倍率)", L"Magnifier (Drag & Zoom)", L"拡大鏡 (ドラッグ＆倍率調整)", L"돋보기 (드래그 및 배율 조절)", L"Loupe (Glisser et zoomer)", L"Lupe (Ziehen & Zoomen)", L"Lupa (Arrastrar y zoom)" },
    // PresStep
    { L"序号步骤标记 (点击依次生成 ① ② ③)", L"序號步驟標記 (點擊依序產生 ① ② ③)", L"Step Markers (Click for ① ② ③)", L"連番ステップ (クリックで ① ② ③)", L"단계 번호 표시 (클릭으로 ① ② ③)", L"Marqueurs d'étape (① ② ③)", L"Schrittmarkierungen (① ② ③)", L"Pasos numerados (① ② ③)" },
    // PresText
    { L"多行文字工具 (Enter换行 / Ctrl+Enter完成 / 双击可再编辑)", L"多行文字工具 (Enter換行 / Ctrl+Enter完成 / 雙擊可再編輯)", L"Multiline Text (Enter newline / Ctrl+Enter done / Double-click edit)", L"複数行テキスト (Enter改行 / Ctrl+Enter確定 / ダブルクリック再編集)", L"여러 줄 텍스트 (Enter 줄바꿈 / Ctrl+Enter 완료 / 더블클릭 재편집)", L"Texte multiligne (Entrée ligne / Ctrl+Entrée valider)", L"Mehrzeiliger Text (Enter Umbruch / Strg+Enter fertig)", L"Texto multilínea (Enter salto / Ctrl+Enter listo)" },
    // PresSpotlight
    { L"聚光灯 (滚轮调大小 / Esc返回)", L"聚光燈 (滾輪調大小 / Esc返回)", L"Spotlight (Wheel resize / Esc back)", L"スポットライト (ホイール調整 / Esc戻る)", L"스포트라이트 (휠 크기 조절 / Esc 복귀)", L"Projecteur (Molette taille / Échap retour)", L"Spotlight (Mausrad Größe / Esc zurück)", L"Foco (Rueda tamaño / Esc volver)" },
    // PresBoard
    { L"切换透明 / 白板 / 黑板", L"切換透明 / 白板 / 黑板", L"Cycle Transparent / White / Black Board", L"透明 / 白板 / 黒板 切替", L"투명 / 화이트보드 / 칠판 전환", L"Transp. / Tableau blanc / noir", L"Transparent / Weiß / Schwarz", L"Transparente / Pizarra blanca / negra" },
    // PresRipple
    { L"点击波纹开关", L"點擊波紋開關", L"Click Ripple Toggle", L"クリック波紋切替", L"클릭 물결 전환", L"Onde de clic", L"Klick-Welle umschalten", L"Onda de clic" },
    // PresKeyOsd
    { L"按键显示开关", L"按鍵顯示開關", L"Keystroke OSD Toggle", L"キー表示切替", L"키 입력 표시 전환", L"Affichage des touches", L"Tastenanzeige umschalten", L"Mostrar teclas" },
    // PresClear
    { L"清空全部笔迹", L"清空全部筆跡", L"Clear All Annotations", L"すべての描画を消去", L"모든 필기 지우기", L"Tout effacer", L"Alles löschen", L"Borrar todo" },
    // PresExit
    { L"退出演示 (Esc / Ctrl+2)", L"結束簡報 (Esc / Ctrl+2)", L"Exit Canvas (Esc / Ctrl+2)", L"キャンバス終了 (Esc / Ctrl+2)", L"캔버스 종료 (Esc / Ctrl+2)", L"Quitter le tableau (Échap / Ctrl+2)", L"Leinwand beenden (Esc / Strg+2)", L"Salir del lienzo (Esc / Ctrl+2)" },
    // GlyphPass
    { L"穿", L"穿", L"PT", L"透", L"통", L"PT", L"DK", L"PT" },
    // GlyphLaser
    { L"激", L"雷", L"LS", L"光", L"레", L"LS", L"LS", L"LS" },
    // GlyphSpot
    { L"聚", L"聚", L"SP", L"灯", L"스", L"SP", L"SP", L"FC" },
    // GlyphBoard
    { L"板", L"板", L"BD", L"板", L"판", L"TB", L"TF", L"PZ" },
    // GlyphRipple
    { L"波", L"波", L"RP", L"波", L"파", L"OD", L"WL", L"OD" },
    // GlyphKeyOsd
    { L"键", L"鍵", L"KY", L"鍵", L"키", L"TC", L"TS", L"TC" },
    // GlyphClear
    { L"清", L"清", L"CL", L"消", L"지", L"EF", L"LS", L"BR" },

    // OcrBtnCopy
    { L"复制", L"複製", L"Copy", L"コピー", L"복사", L"Copier", L"Kopieren", L"Copiar" },
    // OcrBtnTable
    { L"表格", L"表格", L"Table", L"表", L"표", L"Tableau", L"Tabelle", L"Tabla" },
    // OcrBtnBilingual
    { L"双语对照", L"雙語對照", L"Bilingual", L"対訳", L"이중 언어", L"Bilingue", L"Zweisprachig", L"Bilingüe" },
    // OcrStatusFail
    { L"识别失败", L"辨識失敗", L"Failed", L"認識失敗", L"인식 실패", L"Échec", L"Fehlgeschlagen", L"Error" },
    // OcrStatusEmpty
    { L"未识别到文字", L"未辨識到文字", L"No text detected", L"文字が認識されませんでした", L"텍스트가 감지되지 않음", L"Aucun texte détecté", L"Kein Text erkannt", L"Sin texto detectado" },
    // OcrStatusLineFmt
    { L"%zu 行 · %.0fms%s", L"%zu 行 · %.0fms%s", L"%zu lines · %.0fms%s", L"%zu 行 · %.0fms%s", L"%zu줄 · %.0fms%s", L"%zu lignes · %.0fms%s", L"%zu Zeilen · %.0fms%s", L"%zu líneas · %.0fms%s" },
    // OcrStatusTableSuffix
    { L" · 表格", L" · 表格", L" · Table", L" · 表", L" · 표", L" · Tableau", L" · Tabelle", L" · Tabla" },
    // OcrStatusTransNotReady
    { L"翻译未就绪", L"翻譯未就緒", L"Translator unavailable", L"翻訳未準備", L"번역 준비 안 됨", L"Traducteur indisponible", L"Übersetzer nicht bereit", L"Traductor no disponible" },
    // OcrDirZhEn
    { L"中→英", L"中→英", L"ZH→EN", L"中→英", L"중→영", L"ZH→EN", L"ZH→EN", L"ZH→EN" },
    // OcrDirEnZh
    { L"英→中", L"英→中", L"EN→ZH", L"英→中", L"영→중", L"EN→ZH", L"EN→ZH", L"EN→ZH" },
    // OcrTransStatusFmt
    { L"%s · %zu 行 · %.0fms", L"%s · %zu 行 · %.0fms", L"%s · %zu lines · %.0fms", L"%s · %zu 行 · %.0fms", L"%s · %zu줄 · %.0fms", L"%s · %zu lignes · %.0fms", L"%s · %zu Zeilen · %.0fms", L"%s · %zu líneas · %.0fms" },

    // PinClickThroughHint
    { L"贴图已开启鼠标穿透，可在托盘右键菜单恢复", L"貼圖已開啟滑鼠穿透，可在系統匣右鍵選單恢復", L"Pin click-through enabled. Disable from tray menu.", L"固定画像のクリック透過が有効です。トレイから解除できます。", L"고정 이미지 클릭 통과 켜짐. 트레이 메뉴에서 해제할 수 있습니다.", L"Clic traversant activé. Désactivez-le via la barre d'état.", L"Durchklicken für Pin aktiv. Über Infobereich deaktivierbar.", L"Clic transparente activado. Desactívelo desde la bandeja." },
    // PinMenuCopy
    { L"复制图片", L"複製圖片", L"Copy Image", L"画像をコピー", L"이미지 복사", L"Copier l'image", L"Bild kopieren", L"Copiar imagen" },
    // PinMenuSave
    { L"另存为...", L"另存新檔...", L"Save As...", L"名前を付けて保存...", L"다른 이름으로 저장...", L"Enregistrer sous...", L"Speichern unter...", L"Guardar como..." },
    // PinMenuOcr
    { L"识别文字 (OCR)", L"辨識文字 (OCR)", L"Recognize Text (OCR)", L"文字認識 (OCR)", L"텍스트 인식 (OCR)", L"Reconnaître le texte (OCR)", L"Text erkennen (OCR)", L"Reconocer texto (OCR)" },
    // PinMenuTranslate
    { L"离线翻译 (中↔英)", L"離線翻譯 (中↔英)", L"Offline Translate (ZH↔EN)", L"オフライン翻訳 (中↔英)", L"오프라인 번역 (중↔영)", L"Traduction hors ligne (ZH↔EN)", L"Offline-Übersetzung (ZH↔EN)", L"Traducir sin conexión (ZH↔EN)" },
    // PinMenuQr
    { L"识别二维码", L"辨識 QR 碼", L"Scan QR Code", L"QRコード認識", L"QR 코드 스캔", L"Scanner code QR", L"QR-Code scannen", L"Escanear código QR" },
    // PinMenuResetScale
    { L"恢复原始大小 (100%)", L"恢復原始大小 (100%)", L"Reset Scale (100%)", L"元のサイズ (100%)", L"원래 크기 (100%)", L"Taille réelle (100%)", L"Originalgröße (100%)", L"Tamaño original (100%)" },
    // PinMenuExpand
    { L"展开贴图", L"展開貼圖", L"Expand Pin", L"展開", L"펼치기", L"Déplier", L"Erweitern", L"Expandir" },
    // PinMenuCollapse
    { L"折叠为缩略图 (双击)", L"摺疊為縮圖 (雙擊)", L"Collapse to Thumbnail (Double-click)", L"サムネイルに折り畳む (ダブルクリック)", L"썸네일로 접기 (더블클릭)", L"Réduire en miniature (Double-clic)", L"Als Vorschaubild einklappen (Doppelklick)", L"Contraer a miniatura (Doble clic)" },
    // PinMenuClickThrough
    { L"开启鼠标穿透", L"開啟滑鼠穿透", L"Enable Click-Through", L"クリック透過を有効にする", L"마우스 통과 켜기", L"Activer le clic traversant", L"Durchklicken aktivieren", L"Activar clic transparente" },
    // PinMenuClose
    { L"关闭贴图\tEsc", L"關閉貼圖\tEsc", L"Close Pin\tEsc", L"閉じる\tEsc", L"닫기\tEsc", L"Fermer\tÉchap", L"Schließen\tEsc", L"Cerrar\tEsc" },

    // ScrollStatusOcr
    { L"正在识别长图文字...", L"正在辨識長圖文字...", L"Recognizing long screenshot...", L"長画像の文字認識中...", L"긴 스크린샷 텍스트 인식 중...", L"OCR de la capture longue...", L"OCR für Scroll-Aufnahme...", L"Reconociendo captura larga..." },
    // ScrollStatusTooFast
    { L"滚太快了，请回滚一点", L"捲太快了，請回捲一點", L"Scrolled too fast, scroll back slightly", L"速すぎます、少し戻してください", L"너무 빠릅니다. 살짝 되돌리세요", L"Trop rapide, remontez un peu", L"Zu schnell, etwas zurückscrollen", L"Demasiado rápido, retroceda un poco" },
    // ScrollStatusLimitFmt
    { L"已达上限 %d×%d", L"已達上限 %d×%d", L"Limit reached %d×%d", L"上限到達 %d×%d", L"최대 크기 도달 %d×%d", L"Limite atteinte %d×%d", L"Limit erreicht %d×%d", L"Límite alcanzado %d×%d" },
    // ScrollStatusAuto
    { L"自动滚动中...", L"自動捲動中...", L"Auto-scrolling...", L"自動スクロール中...", L"자동 스크롤 중...", L"Défilement auto...", L"Auto-Scroll...", L"Desplazamiento auto..." },
    // ScrollStatusManual
    { L"上下滚动页面...", L"上下捲動頁面...", L"Scroll up/down the page...", L"上下にスクロールしてください...", L"페이지를 위아래로 스크롤하세요...", L"Faites défiler la page...", L"Hoch-/Runterscrollen...", L"Desplace arriba/abajo..." },
    // ScrollStatusAutoSuffix
    { L" · 自动", L" · 自動", L" · Auto", L" · 自動", L" · 자동", L" · Auto", L" · Auto", L" · Auto" },
    // GlyphScrollAuto
    { L"滚", L"捲", L"Au", L"自", L"자", L"Au", L"Au", L"Au" },
    // ScrollSavedFmt
    { L"已保存长截图：%s", L"已儲存長截圖：%s", L"Long screenshot saved: %s", L"長画像を保存しました：%s", L"긴 스크린샷 저장됨: %s", L"Capture longue enregistrée : %s", L"Scroll-Aufnahme gespeichert: %s", L"Captura larga guardada: %s" },
    // ScrollCopiedFmt
    { L"长截图已复制到剪贴板 (%d × %d)", L"長截圖已複製到剪貼簿 (%d × %d)", L"Long screenshot copied (%d × %d)", L"長画像をコピーしました (%d × %d)", L"긴 스크린샷 복사됨 (%d × %d)", L"Capture longue copiée (%d × %d)", L"Scroll-Aufnahme kopiert (%d × %d)", L"Captura larga copiada (%d × %d)" },
    // ScrollOcrCopied
    { L"已复制长图识别文本", L"已複製長圖辨識文字", L"Long screenshot OCR text copied", L"長画像の認識テキストをコピーしました", L"긴 스크린샷 인식 텍스트 복사됨", L"Texte OCR copié", L"OCR-Text kopiert", L"Texto OCR copiado" },

    // QrNoCode
    { L"未检测到可识别的二维码", L"未偵測到可辨識的 QR 碼", L"No QR code detected", L"QRコードが検出されませんでした", L"QR 코드를 감지하지 못했습니다", L"Aucun code QR détecté", L"Kein QR-Code erkannt", L"No se detectó código QR" },
    // QrTitle
    { L"YGShot - 二维码识别", L"YGShot - QR 碼辨識", L"YGShot - QR Scanner", L"YGShot - QRコード認識", L"YGShot - QR 스캐너", L"YGShot - Scanner QR", L"YGShot - QR-Scanner", L"YGShot - Escáner QR" },
    // QrLinkPromptFmt
    { L"已识别二维码链接并复制到剪贴板：\r\n\r\n%s\r\n\r\n是否在默认浏览器中打开？", L"已辨識 QR 碼連結並複製到剪貼簿：\r\n\r\n%s\r\n\r\n是否在預設瀏覽器中開啟？", L"QR link copied to clipboard:\r\n\r\n%s\r\n\r\nOpen in default browser?", L"QRリンクをクリップボードにコピーしました：\r\n\r\n%s\r\n\r\nブラウザで開きますか？", L"QR 링크를 클립보드에 복사했습니다:\r\n\r\n%s\r\n\r\n기본 브라우저에서 열까요?", L"Lien QR copié dans le presse-papiers :\r\n\r\n%s\r\n\r\nOuvrir dans le navigateur ?", L"QR-Link in Zwischenablage kopiert:\r\n\r\n%s\r\n\r\nIm Standardbrowser öffnen?", L"Enlace QR copiado al portapapeles:\r\n\r\n%s\r\n\r\n¿Abrir en el navegador?" },
    // QrTextPromptFmt
    { L"已识别二维码内容并复制到剪贴板：\r\n\r\n%s", L"已辨識 QR 碼內容並複製到剪貼簿：\r\n\r\n%s", L"QR content copied to clipboard:\r\n\r\n%s", L"QR内容をクリップボードにコピーしました：\r\n\r\n%s", L"QR 내용을 클립보드에 복사했습니다:\r\n\r\n%s", L"Contenu QR copié dans le presse-papiers :\r\n\r\n%s", L"QR-Inhalt in Zwischenablage kopiert:\r\n\r\n%s", L"Contenido QR copiado al portapapeles:\r\n\r\n%s" },
    // MoreSystemFonts
    { L"更多系统字体...", L"更多系統字型...", L"More System Fonts...", L"その他のシステムフォント...", L"더 많은 시스템 글꼴...", L"Plus de polices système...", L"Weitere Systemschriftarten...", L"Más fuentes del sistema..." },
    // ClipboardEmptyHint
    { L"剪贴板中没有可贴图的图片或文字", L"剪貼簿中沒有可貼圖的圖片或文字", L"No image or text in clipboard to pin", L"クリップボードに固定できる画像や文字がありません", L"클립보드에 고정할 이미지나 텍스트가 없습니다", L"Aucune image ou texte à épingler", L"Kein Bild oder Text in der Zwischenablage", L"No hay imagen o texto en el portapapeles" },
    // ToolMaskBrush
    { L"画笔涂抹", L"畫筆塗抹", L"Brush Paint", L"ブラシ塗り", L"브러시 칠하기", L"Pinceau", L"Pinsel", L"Pincel" },
    // ToolMaskRect
    { L"矩形框选", L"矩形框選", L"Rectangle Area", L"矩形選択", L"사각형 영역", L"Zone rectangulaire", L"Rechteck", L"Rectángulo" },
    // ToolMagCircle
    { L"圆形放大镜", L"圓形放大鏡", L"Circle Magnifier", L"円形拡大鏡", L"원형 돋보기", L"Loupe circulaire", L"Kreis-Lupe", L"Lupa circular" },
    // ToolMagRect
    { L"方形放大镜", L"方形放大鏡", L"Rectangle Magnifier", L"矩形拡大鏡", L"사각형 돋보기", L"Loupe rectangulaire", L"Rechteck-Lupe", L"Lupa rectangular" },
    // ToolTriangle
    { L"三角形", L"三角形", L"Triangle", L"三角形", L"삼각형", L"Triangle", L"Dreieck", L"Triángulo" },
    // ToolDistance
    { L"距离测量", L"距離測量", L"Distance Measure", L"距離測定", L"거리 측정", L"Mesure de distance", L"Abstandsmessung", L"Medición de distancia" },
    // DistAuto
    { L"自动", L"自動", L"Auto", L"自動", L"자동", L"Auto", L"Auto", L"Auto" },
    // DistDec0
    { L"整数", L"整數", L"Integer", L"整数", L"정수", L"Entier", L"Ganzzahl", L"Entero" },
    // DistDec1
    { L"1 位小数", L"1 位小數", L"1 Decimal", L"小数1位", L"소수 1자리", L"1 décimale", L"1 Dezimalstelle", L"1 decimal" },
    // DistDec2
    { L"2 位小数", L"2 位小數", L"2 Decimals", L"小数2位", L"소수 2자리", L"2 décimales", L"2 Dezimalstellen", L"2 decimales" },
    // DistDec3
    { L"3 位小数", L"3 位小數", L"3 Decimals", L"小数3位", L"소수 3자리", L"3 décimales", L"3 Dezimalstellen", L"3 decimales" },
    // DistMoreUnits
    { L"更多单位 (px / pt / in / ft / μm)", L"更多單位 (px / pt / in / ft / μm)", L"More units (px / pt / in / ft / μm)", L"その他の単位 (px / pt / in / ft / μm)", L"추가 단위 (px / pt / in / ft / μm)", L"Plus d'unités (px / pt / in / ft / μm)", L"Weitere Einheiten (px / pt / in / ft / μm)", L"Más unidades (px / pt / in / ft / μm)" },
    // DistCustomTip
    { L"点击填写自定义数值（双击距离标注也可修改）", L"點擊填寫自訂數值（雙擊距離標註也可修改）", L"Click to enter custom value (or double-click measure)", L"クリックでカスタム値を入力（ダブルクリック可）", L"클릭하여 사용자 값 입력 (더블클릭 가능)", L"Cliquer pour saisir une valeur personnalisée", L"Klicken für eigenen Wert (oder Doppelklick)", L"Clic para valor personalizado (o doble clic)" },
    // DistDecTip
    { L"小数位数", L"小數位數", L"Decimal Places", L"小数点以下桁数", L"소수 자릿수", L"Décimales", L"Nachkommastellen", L"Decimales" },
    // DistInputTitle
    { L"设置距离数值", L"設定距離數值", L"Set Distance Value", L"距離の数値を設定", L"거리 값 설정", L"Définir la distance", L"Distanzwert festlegen", L"Establecer valor de distancia" },
    // DistInputHint
    { L"输入数字（留空则恢复自动测量）：", L"輸入數字（留空則恢復自動測量）：", L"Enter a number (leave blank for auto):", L"数値を入力（空欄で自動計算に戻す）：", L"숫자 입력 (비우면 자동 측정):", L"Saisir un nombre (vide = auto) :", L"Zahl eingeben (leer = automatisch):", L"Ingrese un número (vacío = automático):" },
    // MagColorHint
    { L"C 复制 · Shift 切换", L"C 複製 · Shift 切換", L"C Copy · Shift Switch", L"C コピー · Shift 切替", L"C 복사 · Shift 전환", L"C Copier · Maj Basculer", L"C Kopieren · Shift Wechseln", L"C Copiar · Shift Cambiar" },
    // OptHkCanvasPass
    { L"画布鼠标穿透", L"畫布滑鼠穿透", L"Canvas Click-Through", L"キャンバス透過切替", L"캔버스 마우스 통과", L"Clic traversant du tableau", L"Leinwand-Durchklicken", L"Clic transparente del lienzo" },
    // OptHkCanvasPassDesc
    { L"演示画布开启时一键切换鼠标穿透与标注状态（默认 Tab）", L"簡報畫布開啟時一鍵切換滑鼠穿透與標註狀態（預設 Tab）", L"Toggle click-through while canvas is active (default: Tab)", L"キャンバス起動中にクリック透過と描画を切替（既定 Tab）", L"캔버스 활성화 시 마우스 통과와 필기 전환 (기본 Tab)", L"Basculer le clic traversant sur le tableau (défaut : Tab)", L"Durchklicken auf aktiver Leinwand umschalten (Standard: Tab)", L"Alternar clic transparente en lienzo activo (por defecto: Tab)" },
    // ToolAngle
    { L"角度测量", L"角度測量", L"Angle Measure", L"角度測定", L"각도 측정", L"Mesure d'angle", L"Winkelmessung", L"Medición de ángulo" },
    // AngleRange360
    { L"360° 完整角模式", L"360° 完整角模式", L"360° Full Angle", L"360° フル角度", L"360° 전체 각도", L"Angle complet 360°", L"360°-Vollwinkel", L"Ángulo completo 360°" },
    // AngleRange180
    { L"180° 劣角模式", L"180° 劣角模式", L"180° Minor Angle", L"180° 内角モード", L"180° 내각 모드", L"Angle 180°", L"180°-Winkel", L"Ángulo 180°" },
    // AngleUnitDeg
    { L"角度单位：度 (°)", L"角度單位：度 (°)", L"Unit: Degree (°)", L"単位：度 (°)", L"단위: 도 (°)", L"Unité : degré (°)", L"Einheit: Grad (°)", L"Unidad: grados (°)" },
    // AngleUnitRad
    { L"角度单位：弧度 (rad)", L"角度單位：弧度 (rad)", L"Unit: Radian (rad)", L"単位：ラジアン (rad)", L"단위: 라디안 (rad)", L"Unité : radian (rad)", L"Einheit: Radiant (rad)", L"Unidad: radianes (rad)" },
    // ToolWatermark
    { L"水印", L"浮水印", L"Watermark", L"透かし", L"워터마크", L"Filigrane", L"Wasserzeichen", L"Marca de agua" },
    // WatermarkTextTip
    { L"点击直接修改水印文字", L"點擊直接修改浮水印文字", L"Click to edit watermark text", L"クリックして透かし文字を編集", L"클릭하여 워터마크 텍스트 편집", L"Cliquer pour modifier le filigrane", L"Klicken zum Bearbeiten des Wasserzeichens", L"Clic para editar el texto" },
    // LblAngle
    { L"角度", L"角度", L"Angle", L"角度", L"각도", L"Angle", L"Winkel", L"Ángulo" },
    // LblOpacity
    { L"透明", L"透明", L"Alpha", L"透明", L"투명", L"Opac.", L"Deck.", L"Opac." },
    // WatermarkClear
    { L"清除水印", L"清除浮水印", L"Clear Watermark", L"透かしをクリア", L"워터마크 지우기", L"Effacer le filigrane", L"Wasserzeichen löschen", L"Borrar marca" },
    // KeyMouseLeft
    { L"左键", L"左鍵", L"LMB", L"左クリック", L"좌클릭", L"ClicG", L"LMT", L"ClicIzq" },
    // KeyMouseRight
    { L"右键", L"右鍵", L"RMB", L"右クリック", L"우클릭", L"ClicD", L"RMT", L"ClicDer" },
    // OptOcrDisplayMode
    { L"OCR / 翻译结果显示方式", L"OCR / 翻譯結果顯示方式", L"OCR / Translation Display", L"OCR・翻訳の結果表示", L"OCR / 번역 결과 표시 방식", L"Affichage OCR / Traduction", L"OCR- / Übersetzungsanzeige", L"Vista de OCR / Traducción" },
    // OptOcrDisplayModeDesc
    { L"默认侧边面板展示；可切换为原图覆盖直接在图上划词复制与显示译文", L"預設側邊面板顯示；可切換為原圖覆蓋直接在圖上劃詞複製與顯示譯文", L"Side Panel by default; or Overlay to select text & view translation on image", L"既定はサイドパネル；画像上表示では直接テキスト選択や翻訳表示が可能", L"기본은 측면 패널; 원본 덮어쓰기로 이미지에서 바로 텍스트 선택 가능", L"Panneau latéral par défaut ou superposition directe sur l'image", L"Standardmäßig Seitenpanel oder direktes Overlay auf dem Bild", L"Panel lateral por defecto o superpuesto directamente en la imagen" },
    // OcrModePanel
    { L"侧边面板", L"側邊面板", L"Side Panel", L"サイドパネル", L"측면 패널", L"Panneau", L"Seitenpanel", L"Panel" },
    // OcrModeOverlay
    { L"原图覆盖", L"原圖覆蓋", L"Overlay", L"画像上表示", L"원본 덮어쓰기", L"Superposé", L"Overlay", L"Superpuesto" },
    // OcrOvCopyAll
    { L"复制文本", L"複製文字", L"Copy Text", L"テキストコピー", L"텍스트 복사", L"Copier", L"Kopieren", L"Copiar" },
    // OcrOvShowTrans
    { L"译文", L"譯文", L"Trans", L"訳文", L"번역", L"Trad", L"Übers", L"Trad" },
    // OcrOvShowSrc
    { L"原文", L"原文", L"Orig", L"原文", L"원문", L"Orig", L"Orig", L"Orig" },
    // OcrOvFillSolid
    { L"纯色", L"純色", L"Solid", L"塗り", L"단색", L"Uni", L"Farbe", L"Sólido" },
    // OcrOvFillBlur
    { L"模糊", L"模糊", L"Blur", L"ぼかし", L"흐림", L"Flou", L"Weich", L"Difum" },
    // OcrOvToPanel
    { L"侧边栏", L"側邊欄", L"Panel", L"パネル", L"패널", L"Panneau", L"Panel", L"Panel" },
    // OcrOvOrigTitle
    { L"原图对照", L"原圖對照", L"Original", L"元画像", L"원본 비교", L"Original", L"Original", L"Original" },
    // ToastTransFallbackPanel
    { L"版面较复杂，已自动在侧边栏显示译文", L"版面較複雜，已自動在側邊欄顯示譯文", L"Complex layout — showing translation in side panel", L"レイアウトが複雑なためサイドパネルに表示しました", L"레이아웃이 복잡하여 사이드 패널에 번역을 표시합니다", L"Mise en page complexe — traduction affichée dans le panneau", L"Komplexes Layout — Übersetzung im Seitenpanel", L"Diseño complejo — traducción mostrada en el panel lateral" },
    // ToolSmartErase
    { L"智能橡皮擦（抹除并填充背景）", L"智慧橡皮擦（抹除並填充背景）", L"Smart Eraser (Content-Aware Fill)", L"スマート消しゴム（背景補完消去）", L"스마트 지우개 (배경 채우기)", L"Gomme intelligente (Remplissage)", L"Smart-Radierer (Inhaltsbasiert)", L"Borrador inteligente (Relleno)" },
    // OptSmartSelection
    { L"智能选区（截图）", L"智慧選區（截圖）", L"Smart Selection (Screenshot)", L"スマート選択（スクリーンショット）", L"스마트 영역 선택 (스크린샷)", L"Sélection intelligente (capture d'écran)", L"Intelligente Auswahl (Screenshot)", L"Selección inteligente (captura de pantalla)" },
    // OptSmartSelectionDesc
    { L"悬停自动吸附窗口与 UI 控件，支持滚轮 / Tab 切换父子层级（默认关闭）", L"懸停自動吸附視窗與 UI 控制項，支援滾輪 / Tab 切換父子層級（預設關閉）", L"Auto-detect UI controls on hover with wheel / Tab level switching (off by default)", L"ホバーでUI要素を自動検出し、ホイール/Tabで階層切替（既定オフ）", L"호버 시 UI 요소 자동 감지 및 휠/Tab 계층 전환 (기본 꺼짐)", L"Détection automatique des contrôles UI au survol avec molette / Tab (désactivé par défaut)", L"UI-Elemente beim Zeigen automatisch erkennen, Ebenen per Mausrad / Tab wechseln (standardmäßig aus)", L"Detecta controles UI al pasar el cursor y cambia niveles con rueda / Tab (desactivado por defecto)" },
    // ToolAddRegion
    { L"添加截图区域 (选中区域按 Del 删除)", L"新增截圖區域 (選取區域按 Del 刪除)", L"Add capture region (select & press Del to remove)", L"撮影領域を追加 (選択して Del で削除)", L"캡처 영역 추가 (선택 후 Del 키로 삭제)", L"Ajouter une zone (sélectionner + Suppr pour retirer)", L"Bereich hinzufügen (auswählen & Entf zum Löschen)", L"Añadir área (seleccionar y Supr para quitar)" },
    // ToastAddRegionHint
    { L"拖动框选添加新区域 · 选中区域按 Del 删除 · Esc 取消", L"拖曳框選新增區域 · 選取區域按 Del 刪除 · Esc 取消", L"Drag to add a new region · Del removes selected · Esc cancels", L"ドラッグで新領域を追加 · Delで削除 · Escで取消", L"드래그하여 영역 추가 · Del로 삭제 · Esc로 취소", L"Glisser pour ajouter une zone · Suppr retire · Échap annule", L"Ziehen zum Hinzufügen · Entf löscht · Esc bricht ab", L"Arrastra para añadir área · Supr quita · Esc cancela" },
    // ToastScrollMultiUnsupported
    { L"当前模式下该功能无法使用", L"目前模式下無法使用此功能", L"This feature is unavailable in current mode", L"現在のモードではこの機能は使用できません", L"현재 모드에서는 이 기능을 사용할 수 없습니다", L"Cette fonction est indisponible dans ce mode", L"Diese Funktion ist im aktuellen Modus nicht verfügbar", L"Esta función no está disponible en el modo actual" },
    // TrayRecord
    { L"屏幕录制", L"螢幕錄製", L"Screen Record", L"画面録画", L"화면 녹화", L"Enregistrer l'écran", L"Bildschirmaufnahme", L"Grabar pantalla" },
    // OptHkRecord
    { L"屏幕录制", L"螢幕錄製", L"Screen Record", L"画面録画", L"화면 녹화", L"Enregistrer l'écran", L"Bildschirmaufnahme", L"Grabar pantalla" },
    // OptHkRecordDesc
    { L"框选区域录制 MP4 / GIF 并自动进入剪辑（录屏时可照常截图与画布）", L"框選區域錄製 MP4 / GIF 並自動進入剪輯（錄影時可照常截圖與畫布）", L"Record MP4 / GIF & open editor (capture/canvas remain usable)", L"MP4/GIF録画して編集画面へ（録画中も撮影・キャンバス利用可）", L"MP4/GIF 녹화 후 편집기 열기 (녹화 중 캡처/캔버스 사용 가능)", L"Enregistrer MP4/GIF et éditer (capture/canevas actifs)", L"MP4/GIF aufnehmen & bearbeiten (Aufnahme/Leinwand nutzbar)", L"Grabar MP4/GIF y editar (captura y lienzo disponibles)" },
    // HotkeyBusyRecord
    { L"录屏热键 %s 已被占用，请在设置中更换。", L"錄影熱鍵 %s 已被佔用，請在設定中更換。", L"Record hotkey %s is already in use.", L"録画ホットキー %s は使用中です。", L"녹화 단축키 %s 이(가) 이미 사용 중입니다.", L"Le raccourci %s est déjà utilisé.", L"Aufnahme-Tastenkürzel %s ist belegt.", L"El atajo de grabación %s ya está en uso." },
    // RecSettingsTitle
    { L"屏幕录制设置", L"螢幕錄製設定", L"Screen Recording Settings", L"画面録画設定", L"화면 녹화 설정", L"Paramètres d'enregistrement", L"Aufnahmeeinstellungen", L"Ajustes de grabación" },
    // RecResolution
    { L"屏幕录制清晰度", L"螢幕錄製清晰度", L"Recording Resolution", L"録画解像度", L"녹화 해상도", L"Résolution", L"Auflösung", L"Resolución" },
    // RecFps
    { L"帧率", L"幀率", L"Frame Rate", L"フレームレート", L"프레임레이트", L"Fréquence (FPS)", L"Bildrate", L"Fotogramas" },
    // RecEncoder
    { L"编码器", L"編碼器", L"Encoder", L"エンコーダー", L"인코더", L"Encodeur", L"Encoder", L"Codificador" },
    // RecQuality
    { L"视频画质", L"視訊畫質", L"Video Quality", L"動画品質", L"비디오 품질", L"Qualité vidéo", L"Videoqualität", L"Calidad de vídeo" },
    // RecCaptureApi
    { L"录制捕获 API", L"錄製擷取 API", L"Capture API", L"キャプチャ API", L"캡처 API", L"API de capture", L"Aufnahme-API", L"API de captura" },
    // RecGifResolution
    { L"动图清晰度", L"動圖清晰度", L"GIF Resolution", L"GIF 解像度", L"GIF 해상도", L"Résolution GIF", L"GIF-Auflösung", L"Resolución GIF" },
    // RecGifFps
    { L"动图帧率", L"動圖幀率", L"GIF Frame Rate", L"GIF フレームレート", L"GIF 프레임레이트", L"FPS GIF", L"GIF-Bildrate", L"FPS de GIF" },
    // RecMicDevice
    { L"麦克风设备", L"麥克風裝置", L"Microphone", L"マイクデバイス", L"마이크 장치", L"Microphone", L"Mikrofon", L"Micrófono" },
    // RecCamDevice
    { L"摄像头设备", L"攝影機裝置", L"Camera", L"カメラデバイス", L"카메라 장치", L"Caméra", L"Kamera", L"Cámara" },
    // RecCamStyle
    { L"摄像头风格", L"攝影機風格", L"Camera Style", L"カメラスタイル", L"카메라 스타일", L"Style caméra", L"Kamerastil", L"Estilo cámara" },
    // RecCamRect
    { L"矩形", L"矩形", L"Rect", L"長方形", L"직사각형", L"Rect.", L"Rechteck", L"Rect." },
    // RecCamCircle
    { L"圆形", L"圓形", L"Circle", L"円形", L"원형", L"Cercle", L"Kreis", L"Círculo" },
    // RecCamSquare
    { L"方形", L"方形", L"Square", L"正方形", L"정사각형", L"Carré", L"Quadrat", L"Cuadro" },
    // RecSaveDir
    { L"保存目录", L"儲存目錄", L"Save Folder", L"保存フォルダ", L"저장 폴더", L"Dossier", L"Speicherort", L"Carpeta" },
    // RecChangeDir
    { L"更改", L"變更", L"Change", L"変更", L"변경", L"Modifier", L"Ändern", L"Cambiar" },
    // RecOpenDir
    { L"打开", L"開啟", L"Open", L"開く", L"열기", L"Ouvrir", L"Öffnen", L"Abrir" },
    // RecOrigSize
    { L"原始尺寸", L"原始尺寸", L"Original", L"元のサイズ", L"원본 크기", L"Original", L"Original", L"Original" },
    // RecEncHw
    { L"H.264（硬件）", L"H.264（硬體）", L"H.264 (Hardware)", L"H.264 (ハードウェア)", L"H.264 (하드웨어)", L"H.264 (Matériel)", L"H.264 (Hardware)", L"H.264 (Hardware)" },
    // RecEncSw
    { L"H.264（软件）", L"H.264（軟體）", L"H.264 (Software)", L"H.264 (ソフトウェア)", L"H.264 (소프트웨어)", L"H.264 (Logiciel)", L"H.264 (Software)", L"H.264 (Software)" },
    // RecApiDxgi
    { L"DXGI（推荐）", L"DXGI（推薦）", L"DXGI (Recommended)", L"DXGI (推奨)", L"DXGI (권장)", L"DXGI (Recommandé)", L"DXGI (Empfohlen)", L"DXGI (Recomendado)" },
    // RecApiWgc
    { L"WGC（Win10+）", L"WGC（Win10+）", L"WGC (Win10+)", L"WGC (Win10+)", L"WGC (Win10+)", L"WGC (Win10+)", L"WGC (Win10+)", L"WGC (Win10+)" },
    // RecApiGdi
    { L"GDI（兼容）", L"GDI（相容）", L"GDI (Compatible)", L"GDI (互換)", L"GDI (호환)", L"GDI (Compatible)", L"GDI (Kompatibel)", L"GDI (Compatible)" },
    // RecSysDefault
    { L"系统默认", L"系統預設", L"System Default", L"システム既定", L"시스템 기본값", L"Par défaut", L"Systemstandard", L"Predeterminado" },
    // RecNoCamera
    { L"未检测到摄像头", L"未偵測到攝影機", L"No camera detected", L"カメラが見つかりません", L"카메라를 찾을 수 없음", L"Aucune caméra", L"Keine Kamera", L"Sin cámara" },
    // RecSelectAreaHint
    { L"拖动调整录制区域 · 双击全屏 · 点击红点开始录制", L"拖曳調整錄製區域 · 雙擊全螢幕 · 點擊紅點開始錄製", L"Drag to resize · Double-click fullscreen · Click red dot to record", L"ドラッグで領域調整・ダブルクリックで全画面・赤ボタンで録画開始", L"드래그하여 영역 조정 · 더블클릭 전체화면 · 빨간 버튼으로 녹화", L"Ajuster la zone · Double-clic plein écran · Point rouge pour enregistrer", L"Bereich anpassen · Doppelklick Vollbild · Roter Punkt startet Aufnahme", L"Ajusta el área · Doble clic pantalla completa · Punto rojo para grabar" },
    // EditorTitleMp4
    { L"制作MP4", L"製作MP4", L"Create MP4", L"MP4作成", L"MP4 만들기", L"Créer MP4", L"MP4 erstellen", L"Crear MP4" },
    // EditorTitleGif
    { L"制作GIF", L"製作GIF", L"Create GIF", L"GIF作成", L"GIF 만들기", L"Créer GIF", L"GIF erstellen", L"Crear GIF" },
    // EditorCrop
    { L"裁剪画面", L"裁剪畫面", L"Crop", L"切り抜き", L"화면 자르기", L"Recadrer", L"Zuschneiden", L"Recortar" },
    // EditorSpeed
    { L"变速", L"變速", L"Speed", L"速度", L"배속", L"Vitesse", L"Tempo", L"Velocidad" },
    // EditorAutoZoom
    { L"自动运镜", L"自動運鏡", L"Auto Motion", L"自動カメラ", L"자동 카메라", L"Caméra auto", L"Auto-Kamera", L"Cámara auto" },
    // EditorAddZoom
    { L"添加运镜", L"新增運鏡", L"Add Motion", L"カメラ追加", L"카메라 추가", L"Ajouter caméra", L"Kamera +", L"Añadir cámara" },
    // EditorAddCut
    { L"删减段", L"刪減段", L"Cut", L"カット", L"구간 삭제", L"Couper", L"Schnitt", L"Cortar" },
    // EditorExporting
    { L"正在导出...", L"正在匯出...", L"Exporting...", L"エクスポート中...", L"내보내는 중...", L"Exportation...", L"Exportiere...", L"Exportando..." },
    // EditorExportDone
    { L"已导出：%s", L"已匯出：%s", L"Exported: %s", L"エクスポート完了: %s", L"내보내기 완료: %s", L"Exporté : %s", L"Exportiert: %s", L"Exportado: %s" },
    // EditorCopiedFile
    { L"已复制到剪贴板：%s", L"已複製到剪貼簿：%s", L"Copied to clipboard: %s", L"クリップボードにコピー: %s", L"클립보드에 복사됨: %s", L"Copié : %s", L"Kopiert: %s", L"Copiado: %s" },
    // EditorZoomHint
    { L"运镜", L"運鏡", L"Motion", L"運鏡", L"카메라", L"Mouvement", L"Kamera", L"Cámara" },
    // EditorNoAutoZoom
    { L"未检测到明显的光标点击或停留活动", L"未偵測到明顯的游標點擊或停留活動", L"No significant cursor clicks or dwells detected", L"明確なクリックや静止カーソルが検出されませんでした", L"뚜렷한 커서 클릭이나 머무름이 감지되지 않았습니다", L"Aucun clic ou arrêt notable détecté", L"Keine auffälligen Klicks oder Pausen erkannt", L"No se detectaron clics ni pausas notables" },
    // EditorScaleLbl
    { L"倍率", L"倍率", L"Scale", L"倍率", L"배율", L"Zoom", L"Faktor", L"Escala" },
    // EditorFollowCursor
    { L"跟随鼠标", L"跟隨滑鼠", L"Follow Cursor", L"カーソル追従", L"커서 따라가기", L"Suivre curseur", L"Maus folgen", L"Seguir cursor" },
    // EditorZoomSettingsTip
    { L"运镜曲线与跟随参数设置", L"運鏡曲線與跟隨參數設定", L"Motion curve & follow settings", L"カメラ曲線・追従設定", L"카메라 곡선 및 추적 설정", L"Paramètres de caméra", L"Kamera-Einstellungen", L"Ajustes de cámara" },
    // EditorSmoothConnect
    { L"平滑衔接", L"平滑銜接", L"Smooth Connect", L"シームレス接続", L"부드러운 연결", L"Transition fluide", L"Weicher Übergang", L"Conexión suave" },
    // EditorSmoothConnectDesc
    { L"相邻镜头直连平移", L"相鄰鏡頭直連平移", L"Direct pan between adjacent zooms", L"隣接ズーム間を直接移動", L"인접 줌 직접 이동", L"Panoramique direct entre zooms", L"Direkter Schwenk zwischen Zooms", L"Paneo directo entre zooms" },
    // EditorFollowSmooth
    { L"跟随平滑", L"跟隨平滑", L"Follow Smooth", L"追従スムージング", L"추적 부드러움", L"Lissage suivi", L"Folge-Glättung", L"Suavizado" },
    // EditorMotionBlur
    { L"运动模糊", L"運動模糊", L"Motion Blur", L"モーションブラー", L"모션 블러", L"Flou de mouvement", L"Bewegungsunschärfe", L"Desenfoque" },
    // EditorZoomBoxTag
    { L"放大选区", L"放大選區", L"Zoom Area", L"拡大領域", L"확대 영역", L"Zone de zoom", L"Zoom-Bereich", L"Zona de zoom" },
    // EditorZoomBoxFollowTag
    { L"放大选区 · 跟随鼠标", L"放大選區 · 跟隨滑鼠", L"Zoom Area · Follow Cursor", L"拡大領域・カーソル追従", L"확대 영역 · 커서 추적", L"Zone de zoom · Suivi curseur", L"Zoom-Bereich · Maus folgen", L"Zona de zoom · Seguir cursor" },
    // EditorCurveLbl
    { L"缓动曲线", L"緩動曲線", L"Easing", L"イージング", L"이징 곡선", L"Courbe", L"Kurve", L"Curva" },
    // EditorCurveCubic
    { L"三次平滑", L"三次平滑", L"Cubic", L"3次滑らか", L"3차 부드러움", L"Cubique", L"Kubisch", L"Cúbica" },
    // EditorCurveQuintic
    { L"五次电影", L"五次電影", L"Quintic", L"5次映画", L"5차 시네마", L"Quintique", L"Quintisch", L"Quíntica" },
    // EditorCurveSpring
    { L"弹簧", L"彈簧", L"Spring", L"スプリング", L"스프링", L"Ressort", L"Feder", L"Resorte" },
    // EditorOverlapHint
    { L"当前位置已有区间，请移至空白处添加", L"目前位置已有區間，請移至空白處新增", L"Range already exists here, move playhead to an empty slot", L"この位置には既に区間があります。空き位置に移動してください", L"현재 위치에 이미 구간이 있습니다. 빈 위치로 이동하세요", L"Un bloc existe déjà ici, déplacez le curseur", L"Hier existiert bereits ein Bereich", L"Ya existe un bloque aquí, mueve el cabezal" },
    // TipRecDrag
    { L"拖动移动工具条", L"拖曳移動工具列", L"Drag toolbar", L"ツールバーを移動", L"도구 모음 이동", L"Déplacer la barre", L"Leiste ziehen", L"Arrastrar barra" },
    // TipRecStart
    { L"开始录制", L"開始錄製", L"Start recording", L"録画を開始", L"녹화 시작", L"Démarrer", L"Aufnahme starten", L"Iniciar grabación" },
    // TipRecStop
    { L"停止录制并进入剪辑", L"停止錄製並進入剪輯", L"Stop & open editor", L"録画を停止して編集", L"녹화 중지 및 편집", L"Arrêter et éditer", L"Stoppen & bearbeiten", L"Detener y editar" },
    // TipRecPause
    { L"暂停录制", L"暫停錄製", L"Pause recording", L"一時停止", L"일시정지", L"Pause", L"Pausieren", L"Pausar" },
    // TipRecResume
    { L"继续录制", L"繼續錄製", L"Resume recording", L"録画を再開", L"녹화 재개", L"Reprendre", L"Fortsetzen", L"Reanudar" },
    // TipRecFormat
    { L"切换导出格式 (MP4 / GIF)", L"切換匯出格式 (MP4 / GIF)", L"Switch format (MP4 / GIF)", L"出力形式を切替 (MP4 / GIF)", L"형식 전환 (MP4 / GIF)", L"Format (MP4 / GIF)", L"Format (MP4 / GIF)", L"Formato (MP4 / GIF)" },
    // TipRecSysAudio
    { L"开关系统声音录制", L"開關系統聲音錄製", L"Toggle system audio", L"システム音声を切替", L"시스템 오디오 전환", L"Son système", L"Systemaudio", L"Audio del sistema" },
    // TipRecMicAudio
    { L"开关麦克风录制", L"開關麥克風錄製", L"Toggle microphone", L"マイクを切替", L"마이크 전환", L"Microphone", L"Mikrofon", L"Micrófono" },
    // TipRecCamera
    { L"开关摄像头画中画", L"開關攝影機畫中畫", L"Toggle webcam overlay", L"カメラを切替", L"웹캠 전환", L"Caméra", L"Kamera", L"Cámara" },
    // TipRecSettings
    { L"屏幕录制设置", L"螢幕錄製設定", L"Recording settings", L"録画設定", L"녹화 설정", L"Paramètres", L"Aufnahmeeinstellungen", L"Ajustes de grabación" },
    // TipRecClose
    { L"关闭录制条", L"關閉錄製列", L"Close recorder", L"録画を閉じる", L"녹화 닫기", L"Fermer", L"Schließen", L"Cerrar" },
    // TipEdPlay
    { L"播放 (Space)", L"播放 (Space)", L"Play (Space)", L"再生 (Space)", L"재생 (Space)", L"Lecture (Espace)", L"Wiedergabe (Leertaste)", L"Reproducir (Espacio)" },
    // TipEdPause
    { L"暂停 (Space)", L"暫停 (Space)", L"Pause (Space)", L"一時停止 (Space)", L"일시정지 (Space)", L"Pause (Espace)", L"Pause (Leertaste)", L"Pausar (Espacio)" },
    // TipEdCut
    { L"在当前位置添加中间删减段", L"在目前位置新增中間刪減段", L"Add cut segment at playhead", L"現在位置にカット区間を追加", L"현재 위치에 삭제 구간 추가", L"Ajouter une coupe", L"Schnitt hinzufügen", L"Añadir corte" },
    // TipEdCrop
    { L"裁剪录制画面区域", L"裁剪錄製畫面區域", L"Crop video frame", L"画面を切り抜き", L"화면 자르기", L"Recadrer la vidéo", L"Bild zuschneiden", L"Recortar cuadro" },
    // TipEdSpeed
    { L"在当前位置添加加速 / 减速区域", L"在目前位置新增加速 / 減速區域", L"Add speed up / slow down region", L"速度変更区間を追加", L"배속 구간 추가", L"Ajouter vitesse", L"Tempo-Bereich", L"Añadir velocidad" },
    // TipEdAutoZoom
    { L"根据光标点击与活动自动生成非重叠运镜", L"根據游標點擊與活動自動產生非重疊運鏡", L"Auto-generate motion zooms from cursor clicks & activity", L"カーソルのクリックと動きから自動カメラ運鏡を生成", L"커서 클릭과 움직임 기반 자동 카메라 생성", L"Générer des mouvements auto selon le curseur", L"Auto-Kamerafahrt aus Mausklicks erzeugen", L"Generar cámara automática por clics y actividad" },
    // TipEdAddZoom
    { L"在当前位置添加手动运镜放大区域", L"在目前位置新增手動運鏡放大區域", L"Add manual zoom motion region", L"現在位置に手動運鏡を追加", L"현재 위치에 수동 카메라 확대 추가", L"Ajouter un zoom manuel", L"Manuelle Kamerafahrt hinzufügen", L"Añadir cámara manual" },
    // TipEdOpenDir
    { L"打开录制保存目录", L"開啟錄製儲存目錄", L"Open output folder", L"保存フォルダを開く", L"저장 폴더 열기", L"Ouvrir le dossier", L"Ordner öffnen", L"Abrir carpeta" },
    // TipEdSaveAs
    { L"另存为...", L"另存新檔...", L"Save as...", L"名前を付けて保存...", L"다른 이름으로 저장...", L"Enregistrer sous...", L"Speichern unter...", L"Guardar como..." },
    // TipEdExport
    { L"快捷保存到默认目录", L"快速儲存至預設目錄", L"Quick save to default folder", L"既定フォルダへ素早く保存", L"기본 폴더에 빠른 저장", L"Enregistrement rapide", L"Schnell speichern", L"Guardado rápido" },
    // TipEdCopyFile
    { L"保存并复制文件到剪贴板", L"儲存並複製檔案至剪貼簿", L"Save & copy file to clipboard", L"保存してクリップボードへコピー", L"저장 후 클립보드에 복사", L"Enregistrer et copier", L"Speichern & kopieren", L"Guardar y copiar" },
    // RecSelectOverlayHint
    { L"单击选择窗口 · 拖动自由框选区域 · 滚轮 / Tab 切换窗口与全屏 · Esc / 右键取消", L"單擊選擇視窗 · 拖曳自由框選區域 · 滾輪 / Tab 切換視窗與全螢幕 · Esc / 右鍵取消", L"Click window · Drag to select · Wheel / Tab to switch window & fullscreen · Esc / Right-click to cancel", L"クリックでウィンドウ選択・ドラッグで範囲選択・ホイール/Tab でウィンドウと全画面を切替・Esc/右クリック取消", L"창 클릭 · 드래그 영역 선택 · 휠/Tab 으로 창과 전체화면 전환 · Esc / 우클릭 취소", L"Cliquer une fenêtre · Glisser pour choisir · Molette / Tab pour fenêtre & plein écran · Échap annuler", L"Fenster klicken · Bereich ziehen · Mausrad / Tab für Fenster & Vollbild · Esc / Rechtsklick Abbruch", L"Clic en ventana · Arrastra para elegir · Rueda / Tab para ventana y pantalla completa · Esc cancelar" },
    // RecStartFail
    { L"启动录屏失败", L"啟動錄影失敗", L"Failed to start recording", L"録画の開始に失敗しました", L"녹화를 시작하지 못했습니다", L"Échec du démarrage de l'enregistrement", L"Aufnahme konnte nicht gestartet werden", L"No se pudo iniciar la grabación" },
    // RecNoValidVideo
    { L"录制未生成有效视频", L"錄影未產生有效影片", L"No valid video was recorded", L"有効な動画が生成されませんでした", L"유효한 동영상이 생성되지 않았습니다", L"Aucune vidéo valide enregistrée", L"Kein gültiges Video aufgenommen", L"No se generó ningún vídeo válido" },
    // EditorZoomAutoFmt
    { L"自动 %.1f×", L"自動 %.1f×", L"Auto %.1f×", L"自動 %.1f×", L"자동 %.1f×", L"Auto %.1f×", L"Auto %.1f×", L"Auto %.1f×" },
    // EditorZoomFollowFmt
    { L"跟随 %.1f×", L"跟隨 %.1f×", L"Follow %.1f×", L"追従 %.1f×", L"추적 %.1f×", L"Suivi %.1f×", L"Folgen %.1f×", L"Seguir %.1f×" },
    // EditorSpeedSlowFmt
    { L"%s 减速", L"%s 減速", L"%s Slow", L"%s スロー", L"%s 느리게", L"%s Ralenti", L"%s Langsamer", L"%s Lento" },
    // EditorSpeedFastFmt
    { L"%s 加速", L"%s 加速", L"%s Fast", L"%s 倍速", L"%s 빠르게", L"%s Accéléré", L"%s Schneller", L"%s Rápido" },
    // EditorExportCancelled
    { L"已取消导出", L"已取消匯出", L"Export cancelled", L"エクスポートをキャンセルしました", L"내보내기가 취소되었습니다", L"Exportation annulée", L"Export abgebrochen", L"Exportación cancelada" },
    // EditorExportFailed
    { L"导出失败", L"匯出失敗", L"Export failed", L"エクスポートに失敗しました", L"내보내기 실패", L"Échec de l'exportation", L"Export fehlgeschlagen", L"Error al exportar" },
    // EditorExportingBusy
    { L"正在导出，请稍候...", L"正在匯出，請稍候...", L"Exporting, please wait...", L"エクスポート中です。お待ちください...", L"내보내는 중입니다. 잠시 기다려 주세요...", L"Exportation en cours...", L"Export läuft, bitte warten...", L"Exportando, espera..." },
    // TipRecWindowFollow
    { L"窗口跟随 (WGC 单窗口纯净录制，遮挡不入镜)", L"視窗跟隨 (WGC 單視窗純淨錄製，遮擋不入鏡)", L"Window Follow (WGC single-window capture, hides overlays)", L"ウィンドウ追従 (WGC 単一ウィンドウ純粋録画)", L"창 추적 (WGC 단일 창 순수 녹화)", L"Suivi de fenêtre (capture WGC pure)", L"Fenster folgen (reine WGC-Fensteraufnahme)", L"Seguir ventana (captura limpia WGC)" },
    // RecWinFollowOn
    { L"已开启窗口跟随：仅录制目标窗口，弹窗遮挡不入镜", L"已開啟視窗跟隨：僅錄製目標視窗，彈窗遮擋不入鏡", L"Window Follow ON: captures target window only", L"ウィンドウ追従 ON：対象ウィンドウのみ録画", L"창 추적 켜짐: 대상 창만 녹화합니다", L"Suivi de fenêtre activé", L"Fenster folgen EIN: nur Zielfenster", L"Seguimiento de ventana activado" },
    // RecWinFollowOff
    { L"已关闭窗口跟随：按桌面区域录制", L"已關閉視窗跟隨：按桌面區域錄製", L"Window Follow OFF: region capture mode", L"ウィンドウ追従 OFF：範囲録画モード", L"창 추적 꺼짐: 영역 녹화 모드", L"Suivi de fenêtre désactivé", L"Fenster folgen AUS: Bereichsaufnahme", L"Seguimiento de ventana desactivado" },
    // RecWinFollowNoWgc
    { L"窗口跟随需要 Windows 10 1903 及以上系统支持 (WGC 不可用)", L"視窗跟隨需要 Windows 10 1903 及以上系統支援 (WGC 不可用)", L"Window Follow requires Windows 10 1903+ (WGC unavailable)", L"ウィンドウ追従には Windows 10 1903 以降が必要です (WGC 非対応)", L"창 추적은 Windows 10 1903 이상이 필요합니다 (WGC 불가)", L"Suivi de fenêtre requiert Windows 10 1903+ (WGC indisponible)", L"Fenster folgen erfordert Windows 10 1903+ (WGC nicht verfügbar)", L"Seguir ventana requiere Windows 10 1903+ (WGC no disponible)" },
    // RecWinFollowNoWin
    { L"请先单击选中一个应用窗口，再开启窗口跟随", L"請先單擊選中一個應用視窗，再開啟視窗跟隨", L"Please click a target window before enabling Window Follow", L"対象ウィンドウを選択してからウィンドウ追従を有効にしてください", L"먼저 대상 창을 선택한 후 창 추적을 켜세요", L"Sélectionnez d'abord une fenêtre avant d'activer le suivi", L"Bitte zuerst ein Zielfenster auswählen", L"Selecciona una ventana antes de activar el seguimiento" },
    // RecWinFollowInitFail
    { L"WGC 单窗口捕获开启失败，已自动回退区域录制", L"WGC 單視窗捕獲開啟失敗，已自動回退區域錄製", L"WGC window capture failed, fell back to region capture", L"WGC ウィンドウキャプチャに失敗し範囲録画へ切替ました", L"WGC 창 캡처 실패, 영역 녹화로 전환됨", L"Échec WGC, repli sur capture de zone", L"WGC-Aufnahme fehlgeschlagen, Wechsel zu Bereichsaufnahme", L"Fallo en WGC, cambiando a captura de región" },
    // RecZoomMarkHk
    { L"运镜标记快捷键", L"運鏡標記快速鍵", L"Zoom Mark Hotkey", L"運鏡マーク ショートカット", L"카메라 마크 단축키", L"Raccourci repère zoom", L"Zoom-Markierung Taste", L"Atajo marca de zoom" },
    // RecZoomMarkPress
    { L"请按下组合键... (Esc取消)", L"請按下組合鍵... (Esc取消)", L"Press shortcut... (Esc)", L"キーを押してください... (Esc)", L"단축키 입력... (Esc)", L"Appuyez sur une touche... (Échap)", L"Taste drücken... (Esc)", L"Pulsa un atajo... (Esc)" },
    // RecZoomMarkedToast
    { L"已标记运镜焦点", L"已標記運鏡焦點", L"Zoom point marked", L"運鏡ポイントをマークしました", L"카메라 초점 마크됨", L"Point de zoom marqué", L"Zoompunkt markiert", L"Punto de zoom marcado" },
    // RecCamMirror
    { L"左右镜像", L"左右鏡像", L"Mirror", L"左右反転", L"좌우 반전", L"Miroir", L"Spiegeln", L"Espejo" },
    // EditorOverlayBtn
    { L"叠加", L"疊加", L"Overlay", L"重ね表示", L"오버레이", L"Calques", L"Overlay", L"Capas" },
    // TipEdOverlay
    { L"点击波纹、按键提示与摄像头画中画叠加设置", L"點擊波紋、按鍵提示與攝影機畫中畫疊加設定", L"Click ripples, keystroke HUD & webcam overlay settings", L"クリック波紋・キー表示・カメラ画中画の設定", L"클릭 물결, 키 입력 표시 및 웹캠 오버레이 설정", L"Ondes de clic, touches et webcam", L"Klickwellen, Tasten-HUD & Kamera-Overlay", L"Ondas de clic, teclas y cámara PiP" },
    // EditorClickRipples
    { L"点击波纹", L"點擊波紋", L"Click Ripples", L"クリック波紋", L"클릭 물결", L"Ondes de clic", L"Klickwellen", L"Ondas de clic" },
    // EditorKeyOsd
    { L"按键提示", L"按鍵提示", L"Keystroke HUD", L"キー表示", L"키 입력 표시", L"Touches", L"Tasten-HUD", L"Teclas OSD" },
    // EditorCamShow
    { L"显示摄像头", L"顯示攝影機", L"Show Webcam", L"カメラ表示", L"웹캠 표시", L"Afficher caméra", L"Kamera zeigen", L"Mostrar cámara" },
    // EditorCamMirror
    { L"左右镜像", L"左右鏡像", L"Mirror Flip", L"左右反転", L"좌우 반전", L"Miroir", L"Spiegeln", L"Espejo" },
    // EditorCamAutoAvoid
    { L"运镜避让", L"運鏡避讓", L"Zoom Shrink", L"運鏡時縮小", L"확대 시 축소", L"Réduire au zoom", L"Bei Zoom klein", L"Reducir en zoom" },
    // EditorCamPosLbl
    { L"吸附位置", L"吸附位置", L"Snap Pos", L"吸着位置", L"스냅 위치", L"Position", L"Position", L"Posición" },
    // EditorCamSizeLbl
    { L"画面大小", L"畫面大小", L"Cam Size", L"カメラサイズ", L"웹캠 크기", L"Taille", L"Größe", L"Tamaño" },
    // EditorUndone
    { L"已撤销", L"已復原", L"Undone", L"元に戻しました", L"실행 취소됨", L"Annulé", L"Rückgängig", L"Deshecho" },
    // EditorRedone
    { L"已重做", L"已重做", L"Redone", L"やり直しました", L"다시 실행됨", L"Rétabli", L"Wiederhergestellt", L"Rehecho" },
    // EditorSpeedLbl
    { L"倍速", L"倍速", L"Speed", L"速度", L"배속", L"Vitesse", L"Tempo", L"Velocidad" },
    // EditorSpeedFmt
    { L"变速 %.2g×", L"變速 %.2g×", L"Speed %.2g×", L"速度 %.2g×", L"배속 %.2g×", L"Vitesse %.2g×", L"Tempo %.2g×", L"Velocidad %.2g×" },
    // RecAudioOff
    { L"关闭声音", L"關閉聲音", L"Mute / Off", L"オフ", L"끄기", L"Désactiver", L"Aus", L"Desactivar" },
    // RecSysAudioOff
    { L"关闭系统声音", L"關閉系統聲音", L"Mute System Audio", L"システム音声をオフ", L"시스템 오디오 끄기", L"Couper le son système", L"Systemaudio aus", L"Silenciar audio del sistema" },
    // RecMicAudioOff
    { L"关闭麦克风", L"關閉麥克風", L"Mute Microphone", L"マイクをオフ", L"마이크 끄기", L"Couper le micro", L"Mikrofon aus", L"Silenciar micrófono" },
    // EditorCamStreamFailed
    { L"独立摄像头视频流编码失败，本次成片将仅包含屏幕画面", L"獨立攝影機視訊流編碼失敗，本次成片將僅包含螢幕畫面", L"Webcam stream encoding failed; this recording contains only the screen video.", L"カメラ映像の録画に失敗したため、画面映像のみ保存されました。", L"웹캠 스트림 인코딩에 실패하여 화면 영상만 포함됩니다.", L"L'encodage de la webcam a échoué ; seul l'écran a été enregistré.", L"Webcam-Aufnahme fehlgeschlagen; nur der Bildschirm wurde aufgenommen.", L"Error al codificar la cámara; esta grabación solo incluye la pantalla." },
    // EditorErrDirReadOnlyFmt
    { L"保存目录没有写入权限：\n%s\n\n请点击「另存为」或在录屏设置中更换可写目录。", L"儲存目錄沒有寫入權限：\n%s\n\n請點擊「另存新檔」或在錄影設定中更換可寫目錄。", L"No write permission for save folder:\n%s\n\nUse \"Save As\" or pick a writable folder in Recording Settings.", L"保存先フォルダへの書き込み権限がありません：\n%s\n\n「名前を付けて保存」か録画設定で変更してください。", L"저장 폴더에 쓰기 권한이 없습니다:\n%s\n\n'다른 이름으로 저장'을 사용하거나 녹화 설정에서 변경하세요.", L"Impossible d'écrire dans le dossier :\n%s\n\nUtilisez « Enregistrer sous » ou changez de dossier.", L"Keine Schreibrechte für den Zielordner:\n%s\n\nNutzen Sie „Speichern unter“ oder ändern Sie den Ordner.", L"Sin permisos de escritura en la carpeta:\n%s\n\nUse «Guardar como» o cambie la carpeta en Ajustes." },
    // EditorErrCopyFailFmt
    { L"复制视频文件失败（错误码 %lu），请检查磁盘空间或目录权限。", L"複製視訊檔案失敗（錯誤碼 %lu），請檢查磁碟空間或目錄權限。", L"Failed to copy video file (error %lu). Check disk space or folder permissions.", L"動画ファイルのコピーに失敗しました（エラー %lu）。空き容量や権限を確認してください。", L"비디오 파일 복사에 실패했습니다(오류 %lu). 디스크 공간과 권한을 확인하세요.", L"Échec de la copie vidéo (erreur %lu). Vérifiez l'espace disque et les droits.", L"Videodatei konnte nicht kopiert werden (Fehler %lu). Speicherplatz/Rechte prüfen.", L"Error al copiar el vídeo (código %lu). Compruebe el espacio o permisos." },
    // EditorErrMfInit
    { L"Media Foundation 初始化失败，无法导出视频。", L"Media Foundation 初始化失敗，無法匯出視訊。", L"Failed to initialize Media Foundation; cannot export video.", L"Media Foundation の初期化に失敗しました。", L"Media Foundation 초기화에 실패하여 내보낼 수 없습니다.", L"Échec de l'initialisation de Media Foundation.", L"Media Foundation konnte nicht initialisiert werden.", L"Error al inicializar Media Foundation." },
    // EditorErrOpenSrc
    { L"无法打开源录像文件进行解码，请确认原片未被占用或移除。", L"無法開啟來源錄影檔案進行解碼，請確認原片未被佔用或移除。", L"Cannot open source recording for decoding. Ensure the file is not in use or removed.", L"元の録画ファイルを開けません。他のアプリで使用中か削除されていないか確認してください。", L"원본 녹화 파일을 열 수 없습니다. 파일이 사용 중이거나 삭제되지 않았는지 확인하세요.", L"Impossible d'ouvrir la vidéo source pour le décodage.", L"Quellaufnahme konnte zum Dekodieren nicht geöffnet werden.", L"No se puede abrir la grabación original para decodificar." },
    // EditorErrGifWrite
    { L"写入目标 GIF 文件失败（可能被占用或无写权限）。", L"寫入目標 GIF 檔案失敗（可能被佔用或無寫入權限）。", L"Failed to write target GIF file (file may be locked or read-only).", L"GIF ファイルの書き込みに失敗しました（使用中または権限不足）。", L"대상 GIF 파일 쓰기에 실패했습니다(사용 중이거나 권한 없음).", L"Échec de l'écriture du fichier GIF cible.", L"Ziel-GIF-Datei konnte nicht geschrieben werden.", L"Error al escribir el archivo GIF de destino." },
    // EditorErrGifEncode
    { L"GIF 编码失败，请检查磁盘空间后重试。", L"GIF 編碼失敗，請檢查磁碟空間後重試。", L"GIF encoding failed. Check available disk space and try again.", L"GIF エンコードに失敗しました。空き容量を確認してください。", L"GIF 인코딩에 실패했습니다. 디스크 공간을 확인한 후 다시 시도하세요.", L"Échec de l'encodage GIF. Vérifiez l'espace disque.", L"GIF-Codierung fehlgeschlagen. Bitte Speicherplatz prüfen.", L"Error al codificar el GIF. Compruebe el espacio en disco." },
    // EditorErrGifCreate
    { L"无法创建 GIF 输出文件，请检查目标目录权限。", L"無法建立 GIF 輸出檔案，請檢查目標目錄權限。", L"Cannot create output GIF file. Check folder permissions.", L"GIF 出力ファイルを作成できません。フォルダ権限を確認してください。", L"GIF 출력 파일을 만들 수 없습니다. 폴더 권한을 확인하세요.", L"Impossible de créer le fichier GIF de sortie.", L"GIF-Ausgabedatei konnte nicht erstellt werden.", L"No se puede crear el archivo GIF de salida." },
    // EditorErrMp4Create
    { L"无法创建 MP4 编码器或写入目标文件，请检查目录写权限与磁盘空间。", L"無法建立 MP4 編碼器或寫入目標檔案，請檢查目錄寫入權限與磁碟空間。", L"Failed to create MP4 encoder or output file. Check folder permissions and disk space.", L"MP4 エンコーダまたは出力ファイルの作成に失敗しました。", L"MP4 인코더 또는 출력 파일을 만들 수 없습니다. 권한과 디스크 공간을 확인하세요.", L"Impossible de créer l'encodeur ou le fichier MP4.", L"MP4-Encoder oder Ausgabedatei konnte nicht erstellt werden.", L"No se pudo crear el codificador o archivo MP4." },
    // EditorErrMp4Save
    { L"保存最终 MP4 文件失败（目标文件可能被占用或无写权限）。", L"儲存最終 MP4 檔案失敗（目標檔案可能被佔用或無寫入權限）。", L"Failed to save final MP4 file (target may be locked or read-only).", L"最終 MP4 ファイルの保存に失敗しました（使用中または権限不足）。", L"최종 MP4 파일 저장에 실패했습니다(파일이 사용 중이거나 쓰기 권한 없음).", L"Échec de l'enregistrement du fichier MP4 final.", L"Endgültige MP4-Datei konnte nicht gespeichert werden.", L"Error al guardar el archivo MP4 final." },
    // EditorErrMp4Write
    { L"MP4 视频帧编码写入失败，请检查磁盘空间是否充足后重试。", L"MP4 視訊幀編碼寫入失敗，請檢查磁碟空間是否充足後重試。", L"Failed to encode MP4 frame. Check available disk space and retry.", L"MP4 フレームの書き込みに失敗しました。容量を確認して再試行してください。", L"MP4 프레임 인코딩에 실패했습니다. 디스크 공간을 확인하고 다시 시도하세요.", L"Échec d'encodage d'image MP4. Vérifiez l'espace disque et réessayez.", L"MP4-Frame konnte nicht codiert werden. Speicherplatz prüfen und erneut versuchen.", L"Error al codificar fotogramas MP4. Revise el espacio y vuelva a intentarlo." },
    // EditorErrMp4Finalize
    { L"MP4 封装收尾失败，请检查磁盘空间是否充足。", L"MP4 封裝收尾失敗，請檢查磁碟空間是否充足。", L"Failed to finalize MP4 container. Check available disk space.", L"MP4 の仕上げ処理に失敗しました。空き容量を確認してください。", L"MP4 마무리 작업에 실패했습니다. 디스크 공간을 확인하세요.", L"Échec de la finalisation du fichier MP4.", L"MP4-Finalisierung fehlgeschlagen. Speicherplatz prüfen.", L"Error al finalizar el archivo MP4." },
    // EditorCloseExporting
    { L"视频正在导出中，确定要取消导出并关闭窗口吗？", L"視訊正在匯出中，確定要取消匯出並關閉視窗嗎？", L"Export is in progress. Cancel export and close the editor?", L"書き出し処理中です。中止してウィンドウを閉じますか？", L"비디오를 내보내는 중입니다. 취소하고 창을 닫으시겠습니까?", L"Exportation en cours. Annuler et fermer la fenêtre ?", L"Export läuft noch. Abbrechen und Fenster schließen?", L"Exportación en curso. ¿Cancelar y cerrar la ventana?" },
    // EditorCloseUnsaved
    { L"本次录像尚未导出保存，直接关闭将会丢弃这段录像。\n\n• 点击「保存并关闭」：保存录像或工程到 Recordings 目录后关闭\n• 点击「放弃」：放弃这段未保存录像并关闭\n• 点击「取消」：留在剪辑窗口继续编辑", L"本次錄影尚未匯出儲存，直接關閉將會丟棄這段錄影。\n\n• 點擊「儲存並關閉」：儲存錄影或專案到 Recordings 目錄後關閉\n• 點擊「放棄」：放棄這段未儲存錄影並關閉\n• 點擊「取消」：留在剪輯視窗繼續編輯", L"This recording has not been exported yet. Closing now will discard it.\n\n• Save & Close: Save the recording or project to Recordings and close\n• Discard: Discard this unsaved recording and close\n• Cancel: Stay in the editor", L"この録画はまだ保存されていません。このまま閉じると破棄されます。\n\n• 保存して閉じる：録画またはプロジェクトを Recordings に保存して閉じる\n• 破棄：破棄して閉じる\n• キャンセル：編集画面に戻る", L"이 녹화는 아직 내보내지 않았습니다. 지금 닫으면 삭제됩니다.\n\n• 저장 후 닫기: 녹화 또는 프로젝트를 Recordings 폴더에 저장 후 닫기\n• 버리기: 저장하지 않고 닫기\n• 취소: 편집 창에 머무르기", L"Cet enregistrement n'a pas encore été exporté et sera perdu.\n\n• Enregistrer et fermer : enregistrer la vidéo ou le projet dans Recordings\n• Abandonner : ignorer et fermer\n• Annuler : rester dans l'éditeur", L"Diese Aufnahme wurde noch nicht exportiert und geht verloren.\n\n• Speichern und schließen: Aufnahme oder Projekt in Recordings speichern\n• Verwerfen: Verwerfen und schließen\n• Abbrechen: Im Editor bleiben", L"Esta grabación aún no se ha exportado y se perderá al cerrar.\n\n• Guardar y cerrar: guardar la grabación o proyecto en Recordings\n• Descartar: descartar y cerrar\n• Cancelar: seguir editando" },
    // EditorKeptRawFmt
    { L"已为您保留原始录像：%s", L"已為您保留原始錄影：%s", L"Raw recording saved: %s", L"元の録画を保存しました：%s", L"원본 녹화가 저장되었습니다: %s", L"Vidéo brute enregistrée : %s", L"Rohaufnahme gespeichert: %s", L"Grabación original guardada: %s" },
    // EditorKeepRawFailFmt
    { L"保存到目标目录失败，原始录像已安全保留在：\n%s", L"儲存到目標目錄失敗，原始錄影已安全保留在：\n%s", L"Failed to save to destination folder. The raw recording is kept safely at:\n%s", L"保存先へのコピーに失敗しました。元の録画は次の場所に保持されています：\n%s", L"대상 폴더 저장에 실패했습니다. 원본 녹화는 다음 위치에 안전하게 보관됩니다:\n%s", L"Échec de l'enregistrement. La vidéo brute reste conservée ici :\n%s", L"Speichern fehlgeschlagen. Die Rohaufnahme bleibt sicher unter:\n%s", L"Error al guardar. La grabación original se conserva en:\n%s" },
    // EditorOpenFailRecoveredFmt
    { L"视频剪辑窗口未能正常打开（可能是解码器或视频格式异常），\n但您的原始录像已安全保留，未丢失：\n\n%s", L"視訊剪輯視窗未能正常開啟（可能是解碼器或視訊格式異常），\n但您的原始錄影已安全保留，未遺失：\n\n%s", L"The video editor failed to open (decoder or format error),\nbut your raw recording was safely preserved at:\n\n%s", L"動画編集ウィンドウを開けませんでした（デコーダまたは形式エラー）。\n元の録画ファイルは安全に保持されています：\n\n%s", L"비디오 편집 창을 열지 못했습니다(디코더 또는 형식 오류).\n원본 녹화 파일은 안전하게 보관되었습니다:\n\n%s", L"L'éditeur vidéo n'a pas pu s'ouvrir (erreur de décodeur ou de format),\nmais votre enregistrement brut a été conservé ici :\n\n%s", L"Der Videoeditor konnte nicht geöffnet werden (Decoder-/Formatfehler),\nIhre Rohaufnahme wurde jedoch sicher gespeichert unter:\n\n%s", L"No se pudo abrir el editor de vídeo (error de decodificador o formato),\npero su grabación original se ha guardado en:\n\n%s" },
    // TrayRecordDir
    { L"录屏文件夹", L"錄影資料夾", L"Recording Folder", L"録画フォルダー", L"녹화 폴더", L"Dossier d'enregistrement", L"Aufnahmeordner", L"Carpeta de grabaciones" },
    // EditorExportCancelling
    { L"正在取消…", L"正在取消…", L"Cancelling…", L"キャンセル中…", L"취소 중…", L"Annulation…", L"Wird abgebrochen…", L"Cancelando…" },
    // RecStarting
    { L"启动中…", L"啟動中…", L"Starting…", L"起動中…", L"시작 중…", L"Démarrage…", L"Start…", L"Iniciando…" },
    // RecHkBadSelf
    { L"冲突", L"衝突", L"Conflict", L"競合", L"충돌", L"Conflit", L"Konflikt", L"Conflicto" },
    // RecHkBadOther
    { L"已占用", L"已佔用", L"Taken", L"使用中", L"사용 중", L"Occupé", L"Belegt", L"Ocupado" },
    // RecHkBadSingle
    { L"单键风险", L"單鍵風險", L"Single key", L"単キー", L"단일 키", L"Touche seule", L"Einzeltaste", L"Tecla única" },
    // EditorCloseSaveQuit
    { L"保存并关闭", L"儲存並關閉", L"Save & Close", L"保存して閉じる", L"저장 후 닫기", L"Enregistrer et fermer", L"Speichern und schließen", L"Guardar y cerrar" },
    // EditorCloseDiscard
    { L"放弃", L"放棄", L"Discard", L"破棄", L"버리기", L"Abandonner", L"Verwerfen", L"Descartar" },
    // EditorCloseCancelExportQuit
    { L"取消导出并关闭", L"取消匯出並關閉", L"Cancel export & close", L"書き出しを中止して閉じる", L"내보내기 취소 후 닫기", L"Annuler l'export et fermer", L"Export abbrechen und schließen", L"Cancelar y cerrar" },
    // EditorCloseKeepEditing
    { L"继续编辑", L"繼續編輯", L"Keep editing", L"編集を続ける", L"계속 편집", L"Continuer l'édition", L"Weiter bearbeiten", L"Seguir editando" },
    // TipRecBarCapture
    { L"显示工具条", L"顯示工具列", L"Show toolbar", L"ツールバーを表示", L"도구 모음 표시", L"Afficher la barre d'outils", L"Symbolleiste anzeigen", L"Mostrar barra de herramientas" },
    // HkCommonWarn
    { L"常用快捷键，可能与其他程序冲突", L"常用快速鍵，可能與其他程式衝突", L"Common shortcut, may conflict with other apps", L"一般的なショートカット、他のアプリと競合する可能性があります", L"일반 단축키, 다른 프로그램과 충돌할 수 있습니다", L"Raccourci courant, risque de conflit avec d'autres applications", L"Häufiges Kürzel, Konflikt mit anderen Apps möglich", L"Atajo común, puede entrar en conflicto con otras aplicaciones" },
    // HkReserved
    { L"系统保留快捷键，无法使用", L"系統保留快速鍵，無法使用", L"System-reserved shortcut, cannot be used", L"システム予約済みのショートカット、使用できません", L"시스템 예약 단축키, 사용할 수 없습니다", L"Raccourci réservé au système, impossible à utiliser", L"Systemreserviertes Kürzel, nicht verwendbar", L"Atajo reservado por el sistema, no se puede usar" },
    // SettingsSaveFail
    { L"设置无法保存：程序所在目录不可写。请把 YGShot.exe 移到桌面、文档等可写目录后再修改设置。", L"設定無法儲存：程式所在目錄不可寫入。請將 YGShot.exe 移至桌面、文件等可寫入目錄後再修改設定。", L"Settings could not be saved: the folder containing YGShot.exe is not writable. Move it to Desktop/Documents and try again.", L"設定を保存できません：YGShot.exe のあるフォルダーに書き込み権限がありません。デスクトップなど書き込み可能な場所へ移動してください。", L"설정을 저장할 수 없습니다: YGShot.exe가 있는 폴더에 쓰기 권한이 없습니다. 바탕 화면 등 쓰기 가능한 위치로 옮기세요.", L"Impossible d'enregistrer : le dossier de YGShot.exe n'est pas accessible en écriture. Déplacez-le vers le Bureau ou Documents.", L"Einstellungen konnten nicht gespeichert werden: Der Ordner von YGShot.exe ist nicht beschreibbar. Verschieben Sie die EXE z. B. auf den Desktop.", L"No se pudo guardar la configuración: la carpeta de YGShot.exe no permite escritura. Muévalo al Escritorio o Documentos." },
    // EditorErrMp4Stalled
    { L"MP4 硬编收尾超时，导出已停止。请在录制设置中改用软件编码器后重试。", L"MP4 硬編收尾逾時，匯出已停止。請在錄製設定中改用軟體編碼器後重試。", L"Hardware encoder finalize timed out; export stopped. Switch to the software encoder in Settings and retry.", L"ハードウェアエンコーダの終了処理がタイムアウトしたため、書き出しを停止しました。設定でソフトウェアエンコーダに切り替えて再試行してください。", L"하드웨어 인코더 마무리 시간이 초과되어 내보내기를 중단했습니다. 설정에서 소프트웨어 인코더로 변경 후 다시 시도하세요.", L"Finalisation de l'encodeur matériel expirée ; export arrêté. Passez à l'encodeur logiciel dans les paramètres puis réessayez.", L"Finalisierung des Hardware-Encoders hat das Zeitlimit überschritten; Export gestoppt. Wechseln Sie in den Einstellungen zum Software-Encoder und versuchen Sie es erneut.", L"El finalizado del codificador de hardware agotó el tiempo; exportación detenida. Cambie al codificador de software en Ajustes y reintente." },
    // EditorProjectOpenFail
    { L"无法打开该导出项目：文件损坏、源视频已丢失，或当前已有未导出的剪辑窗口。", L"無法開啟該匯出專案：檔案損毀、來源影片已遺失，或目前已有未匯出的剪輯視窗。", L"Cannot open this export project: the file is damaged, its source video is missing, or an unexported editor window is already open.", L"この書き出しプロジェクトを開けません。ファイルの破損、元動画の消失、または未書き出しの編集ウィンドウが開いている可能性があります。", L"내보내기 프로젝트를 열 수 없습니다. 파일 손상, 원본 영상 유실, 또는 내보내지 않은 편집 창이 열려 있습니다.", L"Impossible d'ouvrir ce projet d'export : fichier endommagé, vidéo source absente ou fenêtre d'édition non exportée déjà ouverte.", L"Exportprojekt kann nicht geöffnet werden: Datei beschädigt, Quellvideo fehlt oder ein nicht exportiertes Editorfenster ist bereits geöffnet.", L"No se puede abrir este proyecto de exportación: archivo dañado, vídeo de origen ausente o ya hay una ventana de edición sin exportar." },
    // EditorTimelineResetFmt
    { L"%.1f× · 重置", L"%.1f× · 重設", L"%.1f× · Reset", L"%.1f× · リセット", L"%.1f× · 초기화", L"%.1f× · Réinit.", L"%.1f× · Zurück", L"%.1f× · Rest." },
    // EditorTimelineResetIntFmt
    { L"%.0f× · 重置", L"%.0f× · 重設", L"%.0f× · Reset", L"%.0f× · リセット", L"%.0f× · 초기화", L"%.0f× · Réinit.", L"%.0f× · Zurück", L"%.0f× · Rest." },
    // EditorTimelineZoomHint
    { L"滚轮缩放 · 右键拖动", L"滾輪縮放 · 右鍵拖曳", L"Wheel: Zoom · Right-Drag: Pan", L"ホイールで拡大縮小・右ドラッグで移動", L"휠 확대/축소 · 우클릭 드래그 이동", L"Molette : zoom · Clic droit : déplacer", L"Mausrad: Zoom · Rechtsklick: Verschieben", L"Rueda: zoom · Clic der.: desplazar" },
    // OptHkPinClipboard
    { L"贴图剪贴板", L"貼圖剪貼簿", L"Pin Clipboard", L"クリップボードをピン留め", L"클립보드 고정", L"Épingler le presse-papiers", L"Zwischenablage anheften", L"Fijar portapapeles" },
    // OptHkPinClipboardDesc
    { L"将当前剪贴板中的图片或文本直接置顶贴到桌面（默认未设置）", L"將目前剪貼簿中的圖片或文字直接置頂貼到桌面（預設未設定）", L"Pin the image or text from clipboard directly on screen (unset by default)", L"クリップボードの画像やテキストを直接画面にピン留めします（既定：未設定）", L"클립보드의 이미지나 텍스트를 화면에 바로 고정합니다(기본: 미설정)", L"Épingler l'image ou le texte du presse-papiers à l'écran (non défini par défaut)", L"Bild oder Text aus der Zwischenablage direkt anheften (Standard: nicht festgelegt)", L"Fija la imagen o texto del portapapeles en pantalla (sin asignar por defecto)" },
    // OptHkCollection
    { L"截图收藏夹", L"截圖收藏夾", L"Screenshot Collection", L"スクリーンショット履歴", L"스크린샷 컬렉션", L"Collection de captures", L"Screenshot-Sammlung", L"Colección de capturas" },
    // OptHkCollectionDesc
    { L"快速打开截图收藏夹查看、搜索、复制或贴图历史记录（默认未设置）", L"快速開啟截圖收藏夾檢視、搜尋、複製或貼圖歷史記錄（預設未設定）", L"Quickly open Screenshot Collection to browse, search or pin history (unset by default)", L"スクリーンショット履歴を素早く開いて閲覧・検索・ピン留めします（既定：未設定）", L"스크린샷 컬렉션을 빠르게 열어 기록을 확인·검색·고정합니다(기본: 미설정)", L"Ouvrir rapidement la collection pour consulter, chercher ou épingler (non défini par défaut)", L"Screenshot-Sammlung schnell zum Durchsuchen oder Anheften öffnen (Standard: nicht festgelegt)", L"Abre rápidamente la colección para ver, buscar o fijar capturas (sin asignar por defecto)" },
    // NavTranslate
    { L"翻译", L"翻譯", L"Translate", L"翻訳", L"번역", L"Traduction", L"Übersetzen", L"Traducir" },
    // SecTranslate
    { L"翻译", L"翻譯", L"Translation", L"翻訳設定", L"번역 설정", L"Traduction", L"Übersetzung", L"Traducción" },
    // OptTransProvider
    { L"翻译引擎", L"翻譯引擎", L"Translation Engine", L"翻訳エンジン", L"번역 엔진", L"Moteur de traduction", L"Übersetzungs-Engine", L"Motor de traducción" },
    // OptTransProviderDesc
    { L"默认使用本地离线翻译；可随时切换为 B站 / 豆包 或任意 OpenAI 兼容在线接口", L"預設使用本機離線翻譯；可隨時切換為 B站 / 豆包 或任意 OpenAI 相容線上介面", L"Uses offline translation by default; switch to Bilibili, Doubao, or any OpenAI-compatible API", L"既定はオフライン翻訳です。Bilibili・Doubao・任意の OpenAI 互換 API に切替可能", L"기본은 오프라인 번역이며 Bilibili / Doubao 또는 OpenAI 호환 API로 전환할 수 있습니다", L"Hors ligne par défaut ; basculez vers Bilibili, Doubao ou toute API compatible OpenAI", L"Standardmäßig offline; Wechsel zu Bilibili, Doubao oder OpenAI-kompatibler API möglich", L"Sin conexión por defecto; cambia a Bilibili, Doubao o cualquier API compatible con OpenAI" },
    // TransProvOffline
    { L"离线翻译", L"離線翻譯", L"Offline", L"オフライン", L"오프라인", L"Hors ligne", L"Offline", L"Sin conexión" },
    // TransProvBilibili
    { L"B站在线", L"B站線上", L"Bilibili", L"Bilibili", L"Bilibili", L"Bilibili", L"Bilibili", L"Bilibili" },
    // TransProvDoubao
    { L"豆包在线", L"豆包線上", L"Doubao", L"Doubao", L"Doubao", L"Doubao", L"Doubao", L"Doubao" },
    // TransProvCustom
    { L"自定义", L"自訂", L"Custom", L"カスタム", L"사용자 지정", L"Personnalisé", L"Benutzerdef.", L"Personalizado" },
    // TransOfflineNote
    { L"当前使用本地 Bergamot 离线翻译包（无需联网，默认支持中英互译）。\n如需更自然的译文或日/韩/法/德等多语种翻译，可在上方切换在线接口。", L"目前使用本機 Bergamot 離線翻譯包（無需連網，預設支援中英互譯）。\n如需更自然的譯文或日/韓/法/德等多語種翻譯，可在上方切換線上介面。", L"Using local Bergamot offline engine (no internet required, ZH↔EN).\nSwitch to an online API above for higher quality and more languages.", L"ローカルの Bergamot オフライン翻訳を使用中（通信不要・中英対応）。\nより高品質・多言語翻訳には上のオンライン API を選択してください。", L"로컬 Bergamot 오프라인 번역을 사용 중입니다(인터넷 불필요, 중↔영).\n더 높은 품질과 다국어 번역은 위 온라인 엔진을 선택하세요.", L"Utilise le moteur hors ligne local Bergamot (sans internet, ZH↔EN).\nChoisissez une API en ligne ci-dessus pour plus de langues et de qualité.", L"Lokale Bergamot-Offline-Engine aktiv (kein Internet nötig, ZH↔EN).\nFür höhere Qualität und mehr Sprachen oben eine Online-API wählen.", L"Usando el motor local Bergamot sin conexión (ZH↔EN).\nCambia arriba a una API en línea para mayor calidad y más idiomas." },
    // OptTransUrl
    { L"接口地址", L"介面位址", L"Base URL", L"ベース URL", L"API 주소", L"URL API", L"Basis-URL", L"URL base" },
    // OptTransModel
    { L"模型名称", L"模型名稱", L"Model", L"モデル名", L"모델 이름", L"Modèle", L"Modell", L"Modelo" },
    // OptTransKey
    { L"API Key", L"API Key", L"API Key", L"API キー", L"API 키", L"Clé API", L"API-Key", L"API Key" },
    // TransUrlPlaceholder
    { L"例如 https://api.openai.com/v1", L"例如 https://api.openai.com/v1", L"e.g. https://api.openai.com/v1", L"例：https://api.openai.com/v1", L"예: https://api.openai.com/v1", L"ex. https://api.openai.com/v1", L"z. B. https://api.openai.com/v1", L"ej. https://api.openai.com/v1" },
    // TransModelPlaceholder
    { L"填写模型名或推理接入点 ID", L"填寫模型名或推理接入點 ID", L"Model name or endpoint ID", L"モデル名またはエンドポイント ID", L"모델 이름 또는 엔드포인트 ID", L"Nom du modèle ou endpoint", L"Modellname oder Endpoint-ID", L"Nombre del modelo o endpoint" },
    // TransKeyPlaceholderOpt
    { L"可留空（免 Key 公开接口）", L"可留空（免 Key 公開介面）", L"Optional (no key required)", L"空欄可（キー不要）", L"비워 둘 수 있음(키 불필요)", L"Optionnel (sans clé)", L"Optional (kein Key nötig)", L"Opcional (sin clave)" },
    // TransKeyPlaceholderReq
    { L"输入您的 API Key（仅保存在本地）", L"輸入您的 API Key（僅儲存在本機）", L"Enter your API Key (stored locally only)", L"API キーを入力（ローカルのみ保存）", L"API 키 입력(로컬에만 저장)", L"Saisissez votre clé API (stockée localement)", L"API-Key eingeben (nur lokal gespeichert)", L"Introduce tu API Key (solo local)" },
    // BtnTestConnect
    { L"测试连接", L"測試連線", L"Test Connection", L"接続テスト", L"연결 테스트", L"Tester", L"Testen", L"Probar" },
    // TransTesting
    { L"正在测试连接…", L"正在測試連線…", L"Testing connection…", L"接続テスト中…", L"연결 테스트 중…", L"Test en cours…", L"Verbindung wird getestet…", L"Probando conexión…" },
    // TransTestOkFmt
    { L"连接成功 (%.0fms)：%s", L"連線成功 (%.0fms)：%s", L"Connected (%.0fms): %s", L"接続成功 (%.0fms)：%s", L"연결 성공 (%.0fms): %s", L"Connecté (%.0fms) : %s", L"Verbunden (%.0fms): %s", L"Conectado (%.0fms): %s" },
    // OptTransPrompt
    { L"翻译提示词（支持 {{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}}）", L"翻譯提示詞（支援 {{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}}）", L"System Prompt (supports {{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}})", L"プロンプト（{{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}} 対応）", L"프롬프트 ({{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}} 지원)", L"Prompt système ({{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}})", L"System-Prompt ({{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}})", L"Prompt del sistema ({{SOURCE_LANGUAGE}} / {{TARGET_LANGUAGE}})" },
    // BtnResetPrompt
    { L"恢复默认提示词", L"恢復預設提示詞", L"Reset Prompt", L"既定に戻す", L"기본값 복원", L"Réinitialiser", L"Zurücksetzen", L"Restablecer" },
    // ToolTranslateOnline
    { L"在线翻译", L"線上翻譯", L"Online Translate", L"オンライン翻訳", L"온라인 번역", L"Traduction en ligne", L"Online-Übersetzung", L"Traducir en línea" },
    // StatusTransOnlineRunning
    { L"正在在线翻译...", L"正在線上翻譯...", L"Translating online...", L"オンライン翻訳中...", L"온라인 번역 중...", L"Traduction en ligne...", L"Online-Übersetzung...", L"Traduciendo en línea..." },
    // ErrTransOnlineFail
    { L"在线翻译失败", L"線上翻譯失敗", L"Online translation failed", L"オンライン翻訳に失敗しました", L"온라인 번역 실패", L"Échec de la traduction en ligne", L"Online-Übersetzung fehlgeschlagen", L"Error en traducción en línea" },
    // PinMenuTranslateOnlineFmt
    { L"在线翻译 (%s)", L"線上翻譯 (%s)", L"Online Translate (%s)", L"オンライン翻訳 (%s)", L"온라인 번역 (%s)", L"Traduction en ligne (%s)", L"Online-Übersetzung (%s)", L"Traducir en línea (%s)" },
};

static_assert(std::size(kStrings) == static_cast<size_t>(StrId::Count), "kStrings must match StrId::Count");

int gLangChoice = LG_AUTO;
int gLangEffective = LG_ZH_CN;

} // namespace

int langSystem() {
    LANGID id = GetUserDefaultUILanguage();
    switch (PRIMARYLANGID(id)) {
    case LANG_CHINESE:
        switch (SUBLANGID(id)) {
        case SUBLANG_CHINESE_TRADITIONAL:
        case SUBLANG_CHINESE_HONGKONG:
        case SUBLANG_CHINESE_MACAU:
            return LG_ZH_TW;
        default:
            return LG_ZH_CN;
        }
    case LANG_JAPANESE: return LG_JA;
    case LANG_KOREAN:   return LG_KO;
    case LANG_FRENCH:   return LG_FR;
    case LANG_GERMAN:   return LG_DE;
    case LANG_SPANISH:  return LG_ES;
    default:            return LG_EN;
    }
}

void langChoose(int langId) {
    gLangChoice = (langId >= 0 && langId < LG_COUNT) ? langId : LG_AUTO;
    gLangEffective = (gLangChoice == LG_AUTO) ? langSystem() : gLangChoice;
}

void langInitFromCode(const std::wstring& code) {
    int chosen = LG_AUTO;
    if (!code.empty() && _wcsicmp(code.c_str(), L"auto") != 0) {
        for (int i = 0; i < LG_COUNT; ++i) {
            if (_wcsicmp(code.c_str(), kLangCodes[i]) == 0) {
                chosen = i;
                break;
            }
        }
    }
    langChoose(chosen);
}

int langChoice() {
    return gLangChoice;
}

int langEffective() {
    return gLangEffective;
}

const wchar_t* langCode(int langId) {
    if (langId >= 0 && langId < LG_COUNT) return kLangCodes[langId];
    return L"auto";
}

const wchar_t* langName(int langId) {
    if (langId >= 0 && langId < LG_COUNT) return kLangNames[langId];
    return kLangNames[langSystem()];
}

const wchar_t* tr(StrId id) {
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= static_cast<int>(StrId::Count)) return L"";
    int lang = (gLangEffective >= 0 && gLangEffective < LG_COUNT) ? gLangEffective : LG_ZH_CN;
    return kStrings[idx][lang];
}

} // namespace yg
