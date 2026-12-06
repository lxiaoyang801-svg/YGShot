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
    { L"YGShot (%s 截图 / %s 画布)", L"YGShot (%s 截圖 / %s 畫布)", L"YGShot (%s Capture / %s Canvas)", L"YGShot (%s キャプチャ / %s キャンバス)", L"YGShot (%s 캡처 / %s 캔버스)", L"YGShot (%s Capture / %s Tableau)", L"YGShot (%s Aufnahme / %s Leinwand)", L"YGShot (%s Captura / %s Lienzo)" },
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
    { L"拖动调节放大倍率 (1.5x-4.0x)", L"拖曳調整放大倍率 (1.5x-4.0x)", L"Drag to adjust zoom (1.5x-4.0x)", L"ドラッグで倍率調整 (1.5x-4.0x)", L"드래그하여 확대 배율 조절 (1.5x-4.0x)", L"Glisser pour ajuster le zoom (1.5x-4.0x)", L"Ziehen für Zoomfaktor (1.5x-4.0x)", L"Arrastrar para ajustar zoom (1.5x-4.0x)" },
    // SliderSpot
    { L"拖动调节聚光灯光圈半径 (70-380)", L"拖曳調整聚光燈光圈半徑 (70-380)", L"Drag to adjust spotlight radius (70-380)", L"ドラッグでスポット半径調整 (70-380)", L"드래그하여 스포트라이트 반경 조절 (70-380)", L"Glisser pour le rayon du spot (70-380)", L"Ziehen für Spotlight-Radius (70-380)", L"Arrastrar para radio de foco (70-380)" },
    // SliderLaser
    { L"拖动调节激光笔粗细 (2-16)", L"拖曳調整雷射筆粗細 (2-16)", L"Drag to adjust laser width (2-16)", L"ドラッグでレーザー太さ調整 (2-16)", L"드래그하여 레이저 굵기 조절 (2-16)", L"Glisser pour la largeur du laser (2-16)", L"Ziehen für Laserstärke (2-16)", L"Arrastrar para grosor del láser (2-16)" },
    // SliderStep
    { L"拖动调节序号标记大小 (1-20)", L"拖曳調整序號標記大小 (1-20)", L"Drag to adjust step size (1-20)", L"ドラッグで連番サイズ調整 (1-20)", L"드래그하여 번호 크기 조절 (1-20)", L"Glisser pour la taille des numéros (1-20)", L"Ziehen für Nummerngröße (1-20)", L"Arrastrar para tamaño de paso (1-20)" },

    // GlyphOcr
    { L"文", L"文", L"OCR", L"文", L"글", L"OCR", L"OCR", L"OCR" },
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
    { L"智能选区", L"智慧選區", L"Smart Selection", L"スマート選択", L"스마트 영역 선택", L"Sélection intelligente", L"Intelligente Auswahl", L"Selección inteligente" },
    // OptSmartSelectionDesc
    { L"悬停自动吸附窗口与 UI 控件，支持滚轮 / Tab 切换父子层级（默认关闭）", L"懸停自動吸附視窗與 UI 控制項，支援滾輪 / Tab 切換父子層級（預設關閉）", L"Auto-detect UI controls on hover with wheel / Tab level switching (off by default)", L"ホバーでUI要素を自動検出し、ホイール/Tabで階層切替（既定オフ）", L"호버 시 UI 요소 자동 감지 및 휠/Tab 계층 전환 (기본 꺼짐)", L"Détection automatique des contrôles UI au survol avec molette / Tab (désactivé par défaut)", L"UI-Elemente beim Zeigen automatisch erkennen, Ebenen per Mausrad / Tab wechseln (standardmäßig aus)", L"Detecta controles UI al pasar el cursor y cambia niveles con rueda / Tab (desactivado por defecto)" },
    // ToolAddRegion
    { L"添加截图区域 (选中区域按 Del 删除)", L"新增截圖區域 (選取區域按 Del 刪除)", L"Add capture region (select & press Del to remove)", L"撮影領域を追加 (選択して Del で削除)", L"캡처 영역 추가 (선택 후 Del 키로 삭제)", L"Ajouter une zone (sélectionner + Suppr pour retirer)", L"Bereich hinzufügen (auswählen & Entf zum Löschen)", L"Añadir área (seleccionar y Supr para quitar)" },
    // ToastAddRegionHint
    { L"拖动框选添加新区域 · 选中区域按 Del 删除 · Esc 取消", L"拖曳框選新增區域 · 選取區域按 Del 刪除 · Esc 取消", L"Drag to add a new region · Del removes selected · Esc cancels", L"ドラッグで新領域を追加 · Delで削除 · Escで取消", L"드래그하여 영역 추가 · Del로 삭제 · Esc로 취소", L"Glisser pour ajouter une zone · Suppr retire · Échap annule", L"Ziehen zum Hinzufügen · Entf löscht · Esc bricht ab", L"Arrastra para añadir área · Supr quita · Esc cancela" },
    // ToastScrollMultiUnsupported
    { L"当前模式下该功能无法使用", L"目前模式下無法使用此功能", L"This feature is unavailable in current mode", L"現在のモードではこの機能は使用できません", L"현재 모드에서는 이 기능을 사용할 수 없습니다", L"Cette fonction est indisponible dans ce mode", L"Diese Funktion ist im aktuellen Modus nicht verfügbar", L"Esta función no está disponible en el modo actual" },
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
