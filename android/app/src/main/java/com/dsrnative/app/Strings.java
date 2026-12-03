package com.dsrnative.app;

import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/**
 * Text of the settings menu, the touch layout editor and the first-launch tip, in the game's languages. The menu
 * follows the game language chosen in it (settings.txt `language`).
 */
final class Strings {
    private Strings() {}

    /** The game's languages: settings.txt code and name in the language itself. Same order as the columns below. */
    static final String[] CODES = {"en-US", "fr", "de", "it", "es", "pt", "ru", "ja", "ko", "zh-CN", "zh-TW"};
    static final String[] NAMES = {"English", "Français", "Deutsch", "Italiano", "Español", "Português", "Русский",
            "日本語", "한국어", "简体中文", "繁體中文"};

    private static int sLang = 0;

    /** Index into CODES for a settings.txt language code (regional variants map to their language). */
    static int indexOf(String code) {
        if (code == null) return 0;
        for (int i = 0; i < CODES.length; i++)
            if (CODES[i].equalsIgnoreCase(code)) return i;
        if (code.startsWith("en")) return 0;
        if (code.startsWith("fr")) return 1;
        if (code.startsWith("es")) return 4;
        return 0;
    }

    static void setLanguage(String code) { sLang = indexOf(code); }

    /** Index into CODES for the device's language (before settings.txt can be read). */
    static int deviceLanguage() {
        Locale l = Locale.getDefault();
        String lang = l.getLanguage(), country = l.getCountry(), script = l.getScript();
        if (lang.equals("zh"))
            return script.equals("Hant") || country.equals("TW") || country.equals("HK") || country.equals("MO") ? 10 : 9;
        for (int i = 0; i < CODES.length; i++)
            if (CODES[i].startsWith(lang)) return i;
        return 0;
    }

    /** A text in language `lang` (index into CODES). */
    static String tl(int lang, String key, Object... args) {
        String[] row = TABLE.get(key);
        String s = row == null ? key : (lang < row.length && row[lang] != null ? row[lang] : row[0]);
        return args.length == 0 ? s : String.format(Locale.ROOT, s, args);
    }

    static String t(String key, Object... args) {
        String[] row = TABLE.get(key);
        String s = row == null ? key : (sLang < row.length && row[sLang] != null ? row[sLang] : row[0]);
        return args.length == 0 ? s : String.format(Locale.ROOT, s, args);
    }

    private static final Map<String, String[]> TABLE = new HashMap<>();

    // en, fr, de, it, es, pt, ru, ja, ko, zh-CN, zh-TW
    private static void put(String key, String... text) { TABLE.put(key, text); }

    static {
        put("tab_driver", "Driver", "Pilote", "Treiber", "Driver", "Controlador", "Driver", "Драйвер", "ドライバー",
                "드라이버", "驱动", "驅動");
        put("tab_settings", "Settings", "Paramètres", "Einstellungen", "Impostazioni", "Ajustes", "Configurações",
                "Настройки", "設定", "설정", "设置", "設定");
        put("tab_touch", "Controls", "Commandes", "Steuerung", "Controlli", "Controles", "Controles", "Управление",
                "操作", "조작", "控制", "控制");
        put("tab_language", "Language", "Langue", "Sprache", "Lingua", "Idioma", "Idioma", "Язык", "言語", "언어",
                "语言", "語言");
        put("close", "Close", "Fermer", "Schließen", "Chiudi", "Cerrar", "Fechar", "Закрыть", "閉じる", "닫기", "关闭",
                "關閉");
        put("ok", "OK", "OK", "OK", "OK", "Aceptar", "OK", "ОК", "OK", "확인", "确定", "確定");
        put("hint",
                "Hold − and + for a second to open this menu. Controller: D-pad to move, A to choose, B to close, L / R to switch tabs.",
                "Maintenez − et + une seconde pour ouvrir ce menu. Manette : croix pour se déplacer, A pour choisir, B pour fermer, L / R pour changer d'onglet.",
                "Halte − und + eine Sekunde lang gedrückt, um dieses Menü zu öffnen. Controller: Steuerkreuz zum Bewegen, A zum Auswählen, B zum Schließen, L / R für die Tabs.",
                "Tieni premuti − e + per un secondo per aprire questo menu. Controller: croce direzionale per spostarti, A per scegliere, B per chiudere, L / R per cambiare scheda.",
                "Mantén − y + un segundo para abrir este menú. Mando: cruceta para moverte, A para elegir, B para cerrar, L / R para cambiar de pestaña.",
                "Segure − e + por um segundo para abrir este menu. Controle: direcional para mover, A para escolher, B para fechar, L / R para trocar de aba.",
                "Удерживайте − и + одну секунду, чтобы открыть это меню. Геймпад: крестовина — перемещение, A — выбор, B — закрыть, L / R — вкладки.",
                "− と + を1秒間長押しするとこのメニューが開きます。コントローラー：十字キーで移動、A で決定、B で閉じる、L / R でタブ切り替え。",
                "− 와 + 를 1초 동안 누르면 이 메뉴가 열립니다. 컨트롤러: 방향 버튼으로 이동, A로 선택, B로 닫기, L / R로 탭 전환.",
                "同时按住 − 和 + 一秒即可打开此菜单。手柄：方向键移动，A 选择，B 关闭，L / R 切换标签页。",
                "同時按住 − 和 + 一秒即可開啟此選單。手把：方向鍵移動，A 選擇，B 關閉，L / R 切換分頁。");
        put("applied", "%s: applied", "%s : appliqué", "%s: übernommen", "%s: applicato", "%s: aplicado",
                "%s: aplicado", "%s: применено", "%s：適用しました", "%s: 적용됨", "%s：已应用", "%s：已套用");
        put("next_start", "%s will change the next time you start the game.",
                "%s changera au prochain lancement du jeu.", "%s ändert sich beim nächsten Start des Spiels.",
                "%s cambierà al prossimo avvio del gioco.", "%s cambiará la próxima vez que inicies el juego.",
                "%s mudará na próxima vez que você iniciar o jogo.", "%s изменится при следующем запуске игры.",
                "%sは次回ゲーム起動時に変更されます。", "%s은(는) 다음에 게임을 시작할 때 바뀝니다.", "%s将在下次启动游戏时更改。",
                "%s將在下次啟動遊戲時變更。");
        put("cant_save_t", "Could not save", "Impossible d'enregistrer", "Speichern nicht möglich",
                "Impossibile salvare", "No se pudo guardar", "Não foi possível salvar", "Не удалось сохранить",
                "保存できませんでした", "저장할 수 없습니다", "无法保存", "無法儲存");
        put("cant_save", "settings.txt could not be written:\n%s", "settings.txt n'a pas pu être écrit :\n%s",
                "settings.txt konnte nicht geschrieben werden:\n%s", "Impossibile scrivere settings.txt:\n%s",
                "No se pudo escribir settings.txt:\n%s", "Não foi possível gravar settings.txt:\n%s",
                "Не удалось записать settings.txt:\n%s", "settings.txt に書き込めませんでした：\n%s",
                "settings.txt에 쓸 수 없습니다:\n%s", "无法写入 settings.txt：\n%s", "無法寫入 settings.txt：\n%s");
        put("on", "On", "Activé", "An", "Sì", "Sí", "Ligado", "Вкл", "オン", "켜기", "开", "開");
        put("off", "Off", "Désactivé", "Aus", "No", "No", "Desligado", "Выкл", "オフ", "끄기", "关", "關");
        put("changes_now", "Changes at once.", "S'applique immédiatement.", "Wirkt sofort.", "Si applica subito.",
                "Se aplica al instante.", "Aplica na hora.", "Применяется сразу.", "すぐに反映されます。", "즉시 적용됩니다.",
                "立即生效。", "立即生效。");
        put("changes_next", "Changes at the next start.", "S'applique au prochain lancement.",
                "Wirkt beim nächsten Start.", "Si applica al prossimo avvio.", "Se aplica en el próximo inicio.",
                "Aplica no próximo início.", "Применяется при следующем запуске.", "次回起動時に反映されます。",
                "다음 시작 시 적용됩니다.", "下次启动时生效。", "下次啟動時生效。");
        put("default_mark", "(default)", "(par défaut)", "(Standard)", "(predefinito)", "(predeterminado)",
                "(padrão)", "(по умолчанию)", "（既定）", "(기본값)", "（默认）", "（預設）");

        // ---- Driver tab
        put("gpu_driver", "GPU driver", "Pilote graphique", "Grafiktreiber", "Driver GPU", "Controlador de GPU",
                "Driver da GPU", "Драйвер GPU", "GPU ドライバー", "GPU 드라이버", "GPU 驱动", "GPU 驅動程式");
        put("driver_note",
                "The Vulkan driver the game runs on. The phone's own (system) driver is the default. Others are driver packages (.zip, as made for AdrenoTools) or .so files in %s. A new choice is used from the next start.",
                "Le pilote Vulkan utilisé par le jeu. Par défaut, celui du téléphone (système). Les autres sont des paquets de pilotes (.zip, pour AdrenoTools) ou des fichiers .so dans %s. Un nouveau choix s'applique au prochain lancement.",
                "Der Vulkan-Treiber, mit dem das Spiel läuft. Standard ist der eigene Treiber des Telefons (System). Andere sind Treiberpakete (.zip, für AdrenoTools) oder .so-Dateien in %s. Eine neue Wahl gilt ab dem nächsten Start.",
                "Il driver Vulkan usato dal gioco. Il predefinito è quello del telefono (sistema). Gli altri sono pacchetti di driver (.zip, per AdrenoTools) o file .so in %s. Una nuova scelta vale dal prossimo avvio.",
                "El controlador Vulkan con el que funciona el juego. Por defecto, el del propio teléfono (sistema). Los demás son paquetes de controladores (.zip, para AdrenoTools) o archivos .so en %s. Una nueva elección se usa desde el próximo inicio.",
                "O driver Vulkan usado pelo jogo. O padrão é o do próprio celular (sistema). Os outros são pacotes de driver (.zip, para AdrenoTools) ou arquivos .so em %s. Uma nova escolha vale a partir do próximo início.",
                "Драйвер Vulkan, на котором работает игра. По умолчанию — системный драйвер телефона. Другие — пакеты драйверов (.zip для AdrenoTools) или файлы .so в %s. Новый выбор применяется со следующего запуска.",
                "ゲームが使用する Vulkan ドライバーです。既定はスマートフォン本体（システム）のドライバーです。その他は %s にあるドライバーパッケージ（AdrenoTools 用の .zip）または .so ファイルです。変更は次回起動時から有効です。",
                "게임이 사용하는 Vulkan 드라이버입니다. 기본값은 휴대폰 자체(시스템) 드라이버입니다. 그 밖의 드라이버는 %s에 있는 드라이버 패키지(AdrenoTools용 .zip) 또는 .so 파일입니다. 새로운 선택은 다음 시작부터 사용됩니다.",
                "游戏使用的 Vulkan 驱动。默认使用手机自带（系统）驱动。其他为 %s 中的驱动包（适用于 AdrenoTools 的 .zip）或 .so 文件。新的选择将在下次启动时生效。",
                "遊戲使用的 Vulkan 驅動程式。預設為手機內建（系統）驅動程式。其他為 %s 中的驅動程式套件（適用於 AdrenoTools 的 .zip）或 .so 檔案。新的選擇將在下次啟動時生效。");
        put("in_use_now", "In use now: %s", "Utilisé actuellement : %s", "Derzeit verwendet: %s", "In uso ora: %s",
                "En uso ahora: %s", "Em uso agora: %s", "Сейчас используется: %s", "現在使用中：%s", "현재 사용 중: %s",
                "当前使用：%s", "目前使用：%s");
        put("system_driver", "System driver", "Pilote système", "Systemtreiber", "Driver di sistema",
                "Controlador del sistema", "Driver do sistema", "Системный драйвер", "システムドライバー", "시스템 드라이버",
                "系统驱动", "系統驅動程式");
        put("mark_in_use", "in use now", "utilisé actuellement", "derzeit verwendet", "in uso ora", "en uso ahora",
                "em uso agora", "используется сейчас", "使用中", "사용 중", "正在使用", "使用中");
        put("mark_missing", "file missing", "fichier manquant", "Datei fehlt", "file mancante", "falta el archivo",
                "arquivo ausente", "файл отсутствует", "ファイルがありません", "파일 없음", "文件缺失", "檔案遺失");
        put("add_driver", "Add a driver file…", "Ajouter un fichier de pilote…", "Treiberdatei hinzufügen…",
                "Aggiungi un file driver…", "Añadir un archivo de controlador…", "Adicionar um arquivo de driver…",
                "Добавить файл драйвера…", "ドライバーファイルを追加…", "드라이버 파일 추가…", "添加驱动文件…", "新增驅動程式檔案…");
        put("driver_same", "%s is the driver in use now; it stays in use.",
                "%s est le pilote utilisé actuellement ; il reste utilisé.",
                "%s ist der aktuell verwendete Treiber und bleibt aktiv.", "%s è il driver in uso ora; resta in uso.",
                "%s es el controlador en uso; se seguirá usando.", "%s é o driver em uso agora; ele continua em uso.",
                "%s уже используется и останется.", "%s は現在使用中のドライバーです。そのまま使用されます。",
                "%s은(는) 현재 사용 중인 드라이버이며 계속 사용됩니다.", "%s 是当前正在使用的驱动，将继续使用。",
                "%s 是目前使用中的驅動程式，將繼續使用。");
        put("driver_changed_t", "Driver changed", "Pilote modifié", "Treiber geändert", "Driver cambiato",
                "Controlador cambiado", "Driver alterado", "Драйвер изменён", "ドライバーを変更しました", "드라이버 변경됨",
                "驱动已更改", "驅動程式已變更");
        put("driver_changed",
                "%s will be used the next time you start the game.\n\nClose the app completely and open it again to switch now. If it cannot be loaded, the system driver is used.",
                "%s sera utilisé au prochain lancement du jeu.\n\nFermez complètement l'application puis rouvrez-la pour changer maintenant. S'il ne peut pas être chargé, le pilote système est utilisé.",
                "%s wird beim nächsten Start des Spiels verwendet.\n\nSchließe die App vollständig und öffne sie erneut, um jetzt zu wechseln. Kann er nicht geladen werden, wird der Systemtreiber verwendet.",
                "%s verrà usato al prossimo avvio del gioco.\n\nChiudi completamente l'app e riaprila per cambiare subito. Se non può essere caricato, verrà usato il driver di sistema.",
                "%s se usará la próxima vez que inicies el juego.\n\nCierra la aplicación por completo y ábrela de nuevo para cambiar ahora. Si no se puede cargar, se usará el controlador del sistema.",
                "%s será usado na próxima vez que você iniciar o jogo.\n\nFeche o app completamente e abra de novo para trocar agora. Se ele não puder ser carregado, o driver do sistema será usado.",
                "%s будет использоваться при следующем запуске игры.\n\nЧтобы переключиться сейчас, полностью закройте приложение и откройте снова. Если его не удастся загрузить, будет использован системный драйвер.",
                "%s は次回ゲーム起動時に使用されます。\n\n今すぐ切り替えるには、アプリを完全に終了してから再度開いてください。読み込めない場合はシステムドライバーが使用されます。",
                "%s은(는) 다음에 게임을 시작할 때 사용됩니다.\n\n지금 바꾸려면 앱을 완전히 종료한 뒤 다시 여세요. 불러올 수 없으면 시스템 드라이버가 사용됩니다.",
                "%s 将在下次启动游戏时使用。\n\n如需立即切换，请完全关闭应用后重新打开。如果无法加载，将使用系统驱动。",
                "%s 將在下次啟動遊戲時使用。\n\n如需立即切換，請完全關閉應用程式後重新開啟。若無法載入，將使用系統驅動程式。");
        put("no_picker_t", "No file picker", "Aucun sélecteur de fichiers", "Keine Dateiauswahl",
                "Nessun selettore di file", "No hay selector de archivos", "Nenhum seletor de arquivos", "Нет выбора файлов",
                "ファイル選択がありません", "파일 선택기가 없습니다", "没有文件选择器", "沒有檔案選擇器");
        put("no_picker", "Copy the driver file into %s instead.", "Copiez plutôt le fichier de pilote dans %s.",
                "Kopiere die Treiberdatei stattdessen nach %s.", "Copia invece il file del driver in %s.",
                "Copia el archivo del controlador en %s.", "Copie o arquivo do driver para %s.",
                "Скопируйте файл драйвера в %s.", "代わりにドライバーファイルを %s にコピーしてください。",
                "대신 드라이버 파일을 %s에 복사하세요.", "请改为将驱动文件复制到 %s。", "請改為將驅動程式檔案複製到 %s。");
        put("not_driver_t", "Not a driver", "Ce n'est pas un pilote", "Kein Treiber", "Non è un driver",
                "No es un controlador", "Não é um driver", "Это не драйвер", "ドライバーではありません", "드라이버가 아닙니다",
                "不是驱动", "不是驅動程式");
        put("not_driver", "Choose a driver package (.zip, as made for AdrenoTools) or a .so file.",
                "Choisissez un paquet de pilote (.zip, pour AdrenoTools) ou un fichier .so.",
                "Wähle ein Treiberpaket (.zip, für AdrenoTools) oder eine .so-Datei.",
                "Scegli un pacchetto driver (.zip, per AdrenoTools) o un file .so.",
                "Elige un paquete de controlador (.zip, para AdrenoTools) o un archivo .so.",
                "Escolha um pacote de driver (.zip, para AdrenoTools) ou um arquivo .so.",
                "Выберите пакет драйвера (.zip для AdrenoTools) или файл .so.",
                "ドライバーパッケージ（AdrenoTools 用の .zip）または .so ファイルを選んでください。",
                "드라이버 패키지(AdrenoTools용 .zip) 또는 .so 파일을 선택하세요.",
                "请选择驱动包（适用于 AdrenoTools 的 .zip）或 .so 文件。", "請選擇驅動程式套件（適用於 AdrenoTools 的 .zip）或 .so 檔案。");
        put("driver_added_t", "Driver added", "Pilote ajouté", "Treiber hinzugefügt", "Driver aggiunto",
                "Controlador añadido", "Driver adicionado", "Драйвер добавлен", "ドライバーを追加しました", "드라이버 추가됨",
                "驱动已添加", "驅動程式已新增");
        put("driver_added", "%s was copied to the drivers folder. Choose it in the list to use it.",
                "%s a été copié dans le dossier des pilotes. Choisissez-le dans la liste pour l'utiliser.",
                "%s wurde in den Treiberordner kopiert. Wähle ihn in der Liste, um ihn zu verwenden.",
                "%s è stato copiato nella cartella dei driver. Sceglilo nell'elenco per usarlo.",
                "%s se copió a la carpeta de controladores. Elígelo en la lista para usarlo.",
                "%s foi copiado para a pasta de drivers. Escolha-o na lista para usá-lo.",
                "%s скопирован в папку драйверов. Выберите его в списке, чтобы использовать.",
                "%s をドライバーフォルダーにコピーしました。使用するには一覧から選んでください。",
                "%s을(를) 드라이버 폴더에 복사했습니다. 사용하려면 목록에서 선택하세요.", "%s 已复制到驱动文件夹。在列表中选择它即可使用。",
                "%s 已複製到驅動程式資料夾。在清單中選擇即可使用。");
        put("driver_failed_t", "Could not add the driver", "Impossible d'ajouter le pilote",
                "Treiber konnte nicht hinzugefügt werden", "Impossibile aggiungere il driver",
                "No se pudo añadir el controlador", "Não foi possível adicionar o driver", "Не удалось добавить драйвер",
                "ドライバーを追加できませんでした", "드라이버를 추가할 수 없습니다", "无法添加驱动", "無法新增驅動程式");
        put("driver_failed", "Copying %s failed: %s", "La copie de %s a échoué : %s",
                "Kopieren von %s fehlgeschlagen: %s", "Copia di %s non riuscita: %s", "Error al copiar %s: %s",
                "Falha ao copiar %s: %s", "Не удалось скопировать %s: %s", "%s のコピーに失敗しました：%s", "%s 복사 실패: %s",
                "复制 %s 失败：%s", "複製 %s 失敗：%s");

        // ---- Settings tab
        put("sec_display", "Display", "Affichage", "Anzeige", "Schermo", "Pantalla", "Tela", "Экран", "画面", "화면",
                "显示", "顯示");
        put("fps_t", "Frame rate cap", "Limite d'images par seconde", "Bildratenbegrenzung", "Limite di frame rate",
                "Límite de fotogramas", "Limite de quadros", "Ограничение частоты кадров", "フレームレート上限",
                "프레임 속도 제한", "帧率上限", "影格率上限");
        put("fps_auto", "Auto", "Auto", "Auto", "Auto", "Auto", "Auto", "Авто", "自動", "자동", "自动", "自動");
        put("fps_auto_n", "Auto picks 60, 30 or 20 fps by what your device can hold, and keeps the game at normal speed. When Android reports the phone is getting hot it stays at 30 (20 when very hot) until it cools down.",
                "Auto choisit 60, 30 ou 20 IPS selon ce que l'appareil peut tenir, et garde le jeu à vitesse normale.",
                "Auto wählt 60, 30 oder 20 FPS, je nachdem, was das Gerät schafft, und hält das Spiel auf normaler Geschwindigkeit.",
                "Auto sceglie 60, 30 o 20 FPS in base a ciò che il dispositivo regge e mantiene il gioco a velocità normale.",
                "Auto elige 60, 30 o 20 FPS según lo que aguante tu dispositivo y mantiene el juego a velocidad normal.",
                "Auto escolhe 60, 30 ou 20 FPS conforme o que o aparelho aguenta e mantém o jogo na velocidade normal.",
                "«Авто» выбирает 60, 30 или 20 FPS по возможностям устройства и сохраняет нормальную скорость игры.",
                "自動では端末が維持できる 60・30・20 FPS を選び、ゲームの速度は通常のまま保ちます。",
                "자동은 기기가 유지할 수 있는 60, 30, 20 FPS 중에서 고르며 게임 속도는 정상으로 유지합니다.",
                "自动会根据设备的承受能力选择 60、30 或 20 FPS，并保持游戏正常速度。",
                "自動會依裝置可維持的程度選擇 60、30 或 20 FPS，並保持遊戲正常速度。");
        put("tab_graphics", "Graphics", "Graphismes", "Grafik", "Grafica", "Gráficos", "Gráficos", "Графика", "グラフィック",
                "그래픽", "图形", "圖形");
        put("sec_game", "Game", "Jeu", "Spiel", "Gioco", "Juego", "Jogo", "Игра", "ゲーム", "게임", "游戏", "遊戲");
        put("sec_quality", "Quality", "Qualité", "Qualität", "Qualità", "Calidad", "Qualidade", "Качество", "画質", "품질",
                "画质", "畫質");
        put("perf_t", "Performance mode", "Mode performance", "Leistungsmodus", "Modalità prestazioni",
                "Modo rendimiento", "Modo desempenho", "Режим производительности", "パフォーマンスモード", "성능 모드",
                "性能模式", "效能模式");
        put("perf_n",
                "Lighter effects, lower-resolution shadows and a 75% render scale (the slider above can still be moved).",
                "Effets plus légers, ombres en basse résolution et échelle de rendu à 75 % (le curseur ci-dessus reste réglable).",
                "Leichtere Effekte, Schatten in niedrigerer Auflösung und 75 % Renderskalierung (der Regler oben bleibt einstellbar).",
                "Effetti più leggeri, ombre a risoluzione inferiore e scala di rendering al 75% (il cursore qui sopra resta regolabile).",
                "Efectos más ligeros, sombras de menor resolución y escala de renderizado al 75 % (el control de arriba se puede seguir moviendo).",
                "Efeitos mais leves, sombras em resolução menor e escala de renderização em 75% (o controle acima ainda pode ser ajustado).",
                "Облегчённые эффекты, тени в низком разрешении и масштаб рендеринга 75% (ползунок выше можно менять).",
                "エフェクトを軽くし、影の解像度を下げ、レンダリング倍率を 75% にします（上のスライダーは自由に調整できます）。",
                "가벼운 효과, 낮은 해상도의 그림자, 75% 렌더링 배율을 사용합니다 (위 슬라이더는 계속 조절할 수 있습니다).",
                "更轻的特效、更低分辨率的阴影和 75% 的渲染比例（上方滑块仍可调节）。",
                "更輕的特效、更低解析度的陰影和 75% 的繪製比例（上方滑桿仍可調整）。");
        put("fps_simple", "Simple");
        put("fps_detailed", "Detailed");
        put("fpsgraph_n", "Detailed adds a graph of the last seconds' frame times: the game's frames (white) and, where the driver reports it, when they reached the screen (gold). The lines mark one and two refreshes; a spike is a stutter.");
        put("pacing_t", "Frame pacing");
        put("pacing_n", "Synced: frames are timed to the screen's refreshes (the pacing work since v0.5.0). Classic: the simple 60 FPS limiter of v0.5.0. Compare them with the detailed FPS counter.");
        put("pacing_synced", "Synced to the display");
        put("pacing_classic", "Classic");
        put("touchgpu_t", "Draw with the game's GPU driver");
        put("touchgpu_n", "The touch controls are drawn onto each frame by the game's renderer instead of by Android on the CPU (lighter on the CPU). Turn off if they look wrong or go missing.");
        put("split_t", "Split frames for the GPU");
        put("split_n", "Sends each frame to the GPU in parts so it can start sooner. Auto turns it off while the GPU is busy all the time (it would only cost time) or the driver is slow to take work.");
        put("cpuscale_t", "Helper threads");
        put("cpuscale_n", "How many extra threads fill textures and prepare geometry. Auto: fewer, on the efficiency cores, on phones with 4 or fewer fast cores (less heat, the game keeps its cores); all of them on others.");
        put("cpuscale_full", "Full");
        put("cpuscale_light", "Light");
        put("corelimit_t", "Fast core limit (experimental)");
        put("corelimit_n", "Uses only this many of the fast CPU cores, to act like a phone with fewer of them (testing). Off uses them all.");
        put("sec_gpu", "GPU options (experimental)", "Options GPU (expérimental)", "GPU-Optionen (experimentell)",
                "Opzioni GPU (sperimentale)", "Opciones de GPU (experimental)", "Opções de GPU (experimental)",
                "Параметры GPU (эксперимент.)", "GPU オプション (実験的)", "GPU 옵션 (실험적)", "GPU 选项（实验性）",
                "GPU 選項（實驗性）");
        put("sec_mali", "Mali fixes", "Correctifs Mali", "Mali-Korrekturen", "Correzioni Mali", "Ajustes para Mali",
                "Ajustes para Mali", "Исправления для Mali", "Mali 向け修正", "Mali 수정", "Mali 修复", "Mali 修正");
        put("gpu_n", "For GPUs such as Mali that lack the game's texture formats or draw in tiles. Off unless you are testing.",
                "Pour les GPU comme Mali, sans les formats de texture du jeu ou qui dessinent par tuiles. Désactivé sauf pour des tests.",
                "Für GPUs wie Mali, denen die Texturformate des Spiels fehlen oder die in Kacheln zeichnen. Aus, außer zum Testen.",
                "Per GPU come Mali, prive dei formati di texture del gioco o che disegnano a tile. Disattivato salvo test.",
                "Para GPU como Mali, sin los formatos de textura del juego o que dibujan por mosaicos. Desactivado salvo para pruebas.",
                "Para GPUs como Mali, sem os formatos de textura do jogo ou que desenham em blocos. Desligado, exceto para testes.",
                "Для GPU вроде Mali, без форматов текстур игры или с плиточной отрисовкой. Выключено, если вы не тестируете.",
                "Mali など、ゲームのテクスチャ形式がない、またはタイル方式で描画する GPU 向けです。テスト時以外はオフ。",
                "Mali처럼 게임의 텍스처 형식이 없거나 타일 방식으로 그리는 GPU용입니다. 테스트할 때가 아니면 끄세요.",
                "适用于 Mali 等缺少游戏纹理格式或以分块方式绘制的 GPU。除测试外请保持关闭。",
                "適用於 Mali 等缺少遊戲紋理格式或以分塊方式繪製的 GPU。除測試外請保持關閉。");
        put("malibc_t", "Native BC textures (malisx2, experimental)", "Textures BC natives (malisx2, expérimental)",
                "Native BC-Texturen (malisx2, experimentell)", "Texture BC native (malisx2, sperimentale)",
                "Texturas BC nativas (malisx2, experimental)", "Texturas BC nativas (malisx2, experimental)",
                "Нативные текстуры BC (malisx2, экспериментально)", "ネイティブ BC テクスチャ (malisx2、実験的)",
                "네이티브 BC 텍스처 (malisx2, 실험적)", "原生 BC 纹理（malisx2，实验性）", "原生 BC 紋理（malisx2，實驗性）");
        put("malibc_n",
                "For the malisx2 GPU driver, which samples BC1-7 itself on Mali-G52, G57 and G610. Auto: BC textures are used as they are when the driver reports them (no re-encoding, BC6H and BC7 look right, less CPU and memory). Tested: the same, after a test of every BC format. Off: always converted (ASTC / ETC2 / decoded), as with the system driver. Ignored on other GPUs; turn it off if textures look wrong.",
                "Pour le pilote GPU malisx2, qui lit lui-même BC1-7 sur Mali-G52, G57 et G610. Auto : les textures BC sont utilisées telles quelles quand le pilote les signale (pas de réencodage, BC6H et BC7 s'affichent correctement, moins de CPU et de mémoire). Testé : pareil, après un test de chaque format BC. Désactivé : toujours converties (ASTC / ETC2 / décodées), comme avec le pilote système. Ignoré sur les autres GPU ; désactivez si les textures semblent incorrectes.",
                "Für den GPU-Treiber malisx2, der BC1-7 auf Mali-G52, G57 und G610 selbst abtastet. Auto: BC-Texturen werden unverändert genutzt, wenn der Treiber sie meldet (keine Neukodierung, BC6H und BC7 sehen richtig aus, weniger CPU und Speicher). Getestet: dasselbe, nach einem Test jedes BC-Formats. Aus: immer umgewandelt (ASTC / ETC2 / dekodiert), wie beim System-Treiber. Auf anderen GPUs ohne Wirkung; ausschalten, wenn Texturen falsch aussehen.",
                "Per il driver GPU malisx2, che campiona da solo BC1-7 su Mali-G52, G57 e G610. Auto: le texture BC vengono usate così come sono quando il driver le segnala (nessuna ricodifica, BC6H e BC7 si vedono bene, meno CPU e memoria). Testato: uguale, dopo un test di ogni formato BC. Disattivato: sempre convertite (ASTC / ETC2 / decodificate), come con il driver di sistema. Ignorato su altre GPU; disattiva se le texture sembrano sbagliate.",
                "Para el controlador de GPU malisx2, que muestrea BC1-7 por sí mismo en Mali-G52, G57 y G610. Auto: las texturas BC se usan tal cual cuando el controlador las indica (sin recodificar, BC6H y BC7 se ven bien, menos CPU y memoria). Probado: lo mismo, tras una prueba de cada formato BC. Desactivado: siempre convertidas (ASTC / ETC2 / decodificadas), como con el controlador del sistema. Se ignora en otras GPU; desactívalo si las texturas se ven mal.",
                "Para o driver de GPU malisx2, que amostra BC1-7 por conta própria em Mali-G52, G57 e G610. Auto: as texturas BC são usadas como estão quando o driver as informa (sem recodificar, BC6H e BC7 aparecem corretamente, menos CPU e memória). Testado: o mesmo, após um teste de cada formato BC. Desligado: sempre convertidas (ASTC / ETC2 / decodificadas), como com o driver do sistema. Ignorado em outras GPUs; desligue se as texturas parecerem erradas.",
                "Для GPU-драйвера malisx2, который сам читает BC1-7 на Mali-G52, G57 и G610. Авто: текстуры BC используются как есть, если драйвер их сообщает (без перекодирования, BC6H и BC7 выглядят правильно, меньше нагрузка на CPU и память). Проверено: то же после проверки каждого формата BC. Выкл: всегда преобразуются (ASTC / ETC2 / декодирование), как с системным драйвером. На других GPU игнорируется; выключите, если текстуры выглядят неправильно.",
                "malisx2 GPU ドライバー用です。Mali-G52、G57、G610 で BC1-7 を直接サンプリングします。自動: ドライバーが報告した場合、BC テクスチャをそのまま使います (再エンコードなし、BC6H と BC7 も正しく表示、CPU とメモリを節約)。テスト済み: 同じですが、各 BC 形式をテストしてから使います。オフ: 常に変換 (ASTC / ETC2 / デコード)、システムドライバーと同じです。他の GPU では無視されます。テクスチャがおかしい場合はオフにしてください。",
                "malisx2 GPU 드라이버용입니다. Mali-G52, G57, G610에서 BC1-7을 직접 샘플링합니다. 자동: 드라이버가 보고하면 BC 텍스처를 그대로 사용합니다(재인코딩 없음, BC6H와 BC7도 올바르게 표시, CPU와 메모리 절약). 테스트됨: 같지만 각 BC 형식을 테스트한 뒤 사용합니다. 끄기: 항상 변환(ASTC / ETC2 / 디코딩), 시스템 드라이버와 같습니다. 다른 GPU에서는 무시됩니다. 텍스처가 이상하면 끄세요.",
                "适用于 malisx2 GPU 驱动，它在 Mali-G52、G57 和 G610 上可直接采样 BC1-7。自动：驱动报告支持时直接使用 BC 纹理（无需重新编码，BC6H 和 BC7 显示正确，节省 CPU 和内存）。已测试：相同，但会先测试每种 BC 格式。关闭：始终转换（ASTC / ETC2 / 解码），与系统驱动相同。其他 GPU 上无效；如果纹理看起来不对，请关闭。",
                "適用於 malisx2 GPU 驅動程式，它在 Mali-G52、G57 與 G610 上可直接取樣 BC1-7。自動：驅動程式回報支援時直接使用 BC 紋理（無需重新編碼，BC6H 與 BC7 顯示正確，節省 CPU 與記憶體）。已測試：相同，但會先測試每種 BC 格式。關閉：一律轉換（ASTC / ETC2 / 解碼），與系統驅動程式相同。其他 GPU 上無效；若紋理看起來不對，請關閉。");
        put("malibc_0", "Auto", "Auto", "Auto", "Auto", "Auto", "Auto", "Авто", "自動", "자동", "自动", "自動");
        put("malibc_1", "Tested (all BC formats)", "Testé (tous les formats BC)", "Getestet (alle BC-Formate)",
                "Testato (tutti i formati BC)", "Probado (todos los formatos BC)", "Testado (todos os formatos BC)",
                "Проверено (все форматы BC)", "テスト済み (全 BC 形式)", "테스트됨 (모든 BC 형식)", "已测试（所有 BC 格式）",
                "已測試（所有 BC 格式）");
        put("malibc_2", "Off (always convert)", "Désactivé (toujours convertir)", "Aus (immer umwandeln)",
                "Disattivato (converti sempre)", "Desactivado (convertir siempre)", "Desligado (sempre converter)",
                "Выкл (всегда преобразовывать)", "オフ (常に変換)", "끄기 (항상 변환)", "关闭（始终转换）", "關閉（一律轉換）");
        put("bc1a_t", "Fast ASTC for BC1 textures", "ASTC rapide pour les textures BC1", "Schnelles ASTC für BC1-Texturen",
                "ASTC veloce per le texture BC1", "ASTC rápido para texturas BC1", "ASTC rápido para texturas BC1",
                "Быстрый ASTC для текстур BC1", "BC1 テクスチャの高速 ASTC", "BC1 텍스처용 빠른 ASTC", "BC1 纹理快速 ASTC",
                "BC1 紋理快速 ASTC");
        put("bc1a_n",
                "For GPUs without BC textures but with ASTC (Mali): BC1 textures are rewritten as ASTC 4x4 with the same colours, about 100 times less CPU work than the ETC2 encode, but twice ETC2's GPU memory. Off: ETC2 as before.",
                "Pour les GPU sans textures BC mais avec ASTC (Mali) : les textures BC1 sont réécrites en ASTC 4x4 avec les mêmes couleurs, environ 100 fois moins de travail CPU que l'encodage ETC2, mais deux fois la mémoire GPU de l'ETC2. Désactivé : ETC2 comme avant.",
                "Für GPUs ohne BC-Texturen, aber mit ASTC (Mali): BC1-Texturen werden mit denselben Farben als ASTC 4x4 umgeschrieben, etwa 100-mal weniger CPU-Arbeit als die ETC2-Kodierung, aber doppelt so viel GPU-Speicher wie ETC2. Aus: ETC2 wie bisher.",
                "Per GPU senza texture BC ma con ASTC (Mali): le texture BC1 vengono riscritte in ASTC 4x4 con gli stessi colori, circa 100 volte meno lavoro della CPU rispetto alla codifica ETC2, ma il doppio della memoria GPU di ETC2. Disattivato: ETC2 come prima.",
                "Para GPU sin texturas BC pero con ASTC (Mali): las texturas BC1 se reescriben como ASTC 4x4 con los mismos colores, unas 100 veces menos trabajo de CPU que la codificación ETC2, pero el doble de memoria de GPU que ETC2. Desactivado: ETC2 como antes.",
                "Para GPUs sem texturas BC mas com ASTC (Mali): as texturas BC1 são reescritas como ASTC 4x4 com as mesmas cores, cerca de 100 vezes menos trabalho de CPU que a codificação ETC2, mas o dobro da memória de GPU do ETC2. Desligado: ETC2 como antes.",
                "Для GPU без текстур BC, но с ASTC (Mali): текстуры BC1 переписываются в ASTC 4x4 с теми же цветами — примерно в 100 раз меньше работы ЦП, чем кодирование ETC2, но вдвое больше видеопамяти, чем ETC2. Выкл: ETC2, как раньше.",
                "BC テクスチャ非対応で ASTC 対応の GPU (Mali) 向け: BC1 テクスチャを同じ色のまま ASTC 4x4 に書き換えます。ETC2 エンコードより CPU 負荷が約 100 分の 1 ですが、GPU メモリは ETC2 の 2 倍です。オフ: 従来どおり ETC2。",
                "BC 텍스처는 없지만 ASTC를 지원하는 GPU(Mali)용: BC1 텍스처를 같은 색 그대로 ASTC 4x4로 다시 씁니다. ETC2 인코딩보다 CPU 작업이 약 100분의 1이지만 GPU 메모리는 ETC2의 두 배입니다. 끄기: 기존처럼 ETC2.",
                "适用于不支持 BC 纹理但支持 ASTC 的 GPU（Mali）：BC1 纹理以相同颜色改写为 ASTC 4x4，CPU 工作量约为 ETC2 编码的百分之一，但 GPU 内存是 ETC2 的两倍。关闭：照旧使用 ETC2。",
                "適用於不支援 BC 紋理但支援 ASTC 的 GPU（Mali）：BC1 紋理以相同顏色改寫為 ASTC 4x4，CPU 工作量約為 ETC2 編碼的百分之一，但 GPU 記憶體是 ETC2 的兩倍。關閉：照舊使用 ETC2。");
        put("astc_t",
                "ASTC textures",
                "Textures ASTC",
                "ASTC-Texturen",
                "Texture ASTC",
                "Texturas ASTC",
                "Texturas ASTC",
                "Текстуры ASTC",
                "ASTC テクスチャ",
                "ASTC 텍스처",
                "ASTC 纹理",
                "ASTC 紋理");
        put("astc_n",
                "For GPUs without BC textures but with ASTC (Mali): the game's textures, normal maps included, are re-encoded as ASTC instead of ETC2 or uncompressed. Much less GPU memory and bandwidth, for phones with little RAM. Turn off if textures look wrong.",
                "Pour les GPU sans textures BC mais avec ASTC (Mali) : les textures du jeu, normal maps comprises, sont réencodées en ASTC au lieu d'ETC2 ou non compressées. Beaucoup moins de mémoire GPU et de bande passante, pour les téléphones avec peu de RAM. Désactivez si les textures semblent incorrectes.",
                "Für GPUs ohne BC-Texturen, aber mit ASTC (Mali): Die Texturen des Spiels, Normal Maps eingeschlossen, werden als ASTC statt ETC2 oder unkomprimiert neu kodiert. Viel weniger GPU-Speicher und Bandbreite, für Handys mit wenig RAM. Ausschalten, wenn Texturen falsch aussehen.",
                "Per GPU senza texture BC ma con ASTC (Mali): le texture del gioco, normal map comprese, vengono ricodificate in ASTC invece che ETC2 o non compresse. Molta meno memoria GPU e banda, per telefoni con poca RAM. Disattiva se le texture sembrano sbagliate.",
                "Para GPU sin texturas BC pero con ASTC (Mali): las texturas del juego, mapas de normales incluidos, se recodifican en ASTC en lugar de ETC2 o sin comprimir. Mucha menos memoria de GPU y ancho de banda, para teléfonos con poca RAM. Desactívalo si las texturas se ven mal.",
                "Para GPUs sem texturas BC mas com ASTC (Mali): as texturas do jogo, mapas normais incluídos, são recodificadas em ASTC em vez de ETC2 ou sem compressão. Muito menos memória de GPU e largura de banda, para celulares com pouca RAM. Desligue se as texturas parecerem erradas.",
                "Для GPU без текстур BC, но с ASTC (Mali): текстуры игры, включая карты нормалей, перекодируются в ASTC вместо ETC2 или несжатого вида. Гораздо меньше видеопамяти и пропускной способности, для телефонов с малым объёмом ОЗУ. Выключите, если текстуры выглядят неправильно.",
                "BC テクスチャ非対応で ASTC 対応の GPU (Mali) 向け: ゲームのテクスチャ (法線マップを含む) を ETC2 や非圧縮ではなく ASTC に再エンコードします。GPU メモリと帯域を大幅に節約し、RAM の少ない端末に向きます。テクスチャがおかしい場合はオフにしてください。",
                "BC 텍스처는 없지만 ASTC를 지원하는 GPU(Mali)용: 노멀 맵을 포함한 게임 텍스처를 ETC2나 비압축 대신 ASTC로 다시 인코딩합니다. GPU 메모리와 대역폭이 크게 줄어 RAM이 적은 휴대폰에 좋습니다. 텍스처가 이상하면 끄세요.",
                "适用于不支持 BC 纹理但支持 ASTC 的 GPU（Mali）：游戏纹理（包括法线贴图）重新编码为 ASTC，而不是 ETC2 或未压缩。大幅减少 GPU 内存和带宽，适合内存较小的手机。如果纹理看起来不对，请关闭。",
                "適用於不支援 BC 紋理但支援 ASTC 的 GPU（Mali）：遊戲紋理（包括法線貼圖）重新編碼為 ASTC，而非 ETC2 或未壓縮。大幅減少 GPU 記憶體與頻寬，適合記憶體較小的手機。若紋理看起來不對，請關閉。");
        put("astcb_t", "ASTC block size", "Taille des blocs ASTC", "ASTC-Blockgröße", "Dimensione blocchi ASTC",
                "Tamaño de bloque ASTC", "Tamanho do bloco ASTC", "Размер блока ASTC", "ASTC ブロックサイズ", "ASTC 블록 크기",
                "ASTC 块大小", "ASTC 區塊大小");
        put("astcb_n",
                "With ASTC textures: bigger blocks for the world's textures take much less memory but lose detail (leaves and fences suffer most). The HUD, text and small textures always stay 4x4.",
                "Avec les textures ASTC : des blocs plus grands pour les textures du monde prennent beaucoup moins de mémoire mais perdent des détails (feuillages et grilles surtout). Le HUD, le texte et les petites textures restent toujours en 4x4.",
                "Mit ASTC-Texturen: Größere Blöcke für die Texturen der Welt brauchen viel weniger Speicher, verlieren aber Details (vor allem Laub und Zäune). HUD, Text und kleine Texturen bleiben immer 4x4.",
                "Con le texture ASTC: blocchi più grandi per le texture del mondo occupano molta meno memoria ma perdono dettaglio (soprattutto fogliame e recinzioni). HUD, testo e texture piccole restano sempre 4x4.",
                "Con texturas ASTC: bloques más grandes para las texturas del mundo ocupan mucha menos memoria pero pierden detalle (sobre todo hojas y rejas). El HUD, el texto y las texturas pequeñas siempre quedan en 4x4.",
                "Com texturas ASTC: blocos maiores para as texturas do mundo ocupam muito menos memória, mas perdem detalhes (folhagens e grades principalmente). O HUD, o texto e as texturas pequenas ficam sempre em 4x4.",
                "С текстурами ASTC: крупные блоки для текстур мира занимают намного меньше памяти, но теряют детали (особенно листва и решётки). Интерфейс, текст и мелкие текстуры всегда остаются 4x4.",
                "ASTC テクスチャ使用時: ワールドのテクスチャのブロックを大きくするとメモリが大幅に減りますが、細部が失われます (特に葉や柵)。HUD・文字・小さなテクスチャは常に 4x4 のままです。",
                "ASTC 텍스처 사용 시: 월드 텍스처의 블록이 클수록 메모리를 훨씬 적게 쓰지만 디테일이 줄어듭니다(특히 나뭇잎과 울타리). HUD, 글자, 작은 텍스처는 항상 4x4입니다.",
                "使用 ASTC 纹理时：世界纹理使用更大的块可大幅节省内存，但会损失细节（树叶和栅栏最明显）。HUD、文字和小纹理始终保持 4x4。",
                "使用 ASTC 紋理時：世界紋理使用更大的區塊可大幅節省記憶體，但會損失細節（樹葉與柵欄最明顯）。HUD、文字與小紋理始終保持 4x4。");
        put("astcb_4", "4x4 (best quality)", "4x4 (meilleure qualité)", "4x4 (beste Qualität)", "4x4 (qualità migliore)",
                "4x4 (mejor calidad)", "4x4 (melhor qualidade)", "4x4 (лучшее качество)", "4x4 (最高画質)", "4x4 (최고 품질)",
                "4x4（最佳画质）", "4x4（最佳畫質）");
        put("astcb_6", "6x6", "6x6", "6x6", "6x6", "6x6", "6x6", "6x6", "6x6", "6x6", "6x6", "6x6");
        put("astcb_8", "8x8 (least memory)", "8x8 (moins de mémoire)", "8x8 (wenigster Speicher)", "8x8 (meno memoria)",
                "8x8 (menos memoria)", "8x8 (menos memória)", "8x8 (меньше памяти)", "8x8 (最小メモリ)", "8x8 (최소 메모리)",
                "8x8（最少内存）", "8x8（最少記憶體）");
        put("bc3_t", "Compress BC3 textures (ETC2)", "Compresser les textures BC3 (ETC2)", "BC3-Texturen komprimieren (ETC2)",
                "Comprimi texture BC3 (ETC2)", "Comprimir texturas BC3 (ETC2)", "Comprimir texturas BC3 (ETC2)",
                "Сжимать текстуры BC3 (ETC2)", "BC3 テクスチャを圧縮 (ETC2)", "BC3 텍스처 압축 (ETC2)", "压缩 BC3 纹理 (ETC2)",
                "壓縮 BC3 紋理 (ETC2)");
        put("bc3_n", "4x less texture memory on GPUs without BC support; slightly lossy.",
                "4 fois moins de mémoire de textures sur les GPU sans BC ; légère perte de qualité.",
                "4x weniger Texturspeicher auf GPUs ohne BC; leicht verlustbehaftet.",
                "Memoria texture ridotta di 4 volte sulle GPU senza BC; lievemente lossy.",
                "4 veces menos memoria de texturas en GPU sin BC; con una ligera pérdida.",
                "4x menos memória de texturas em GPUs sem BC; com leve perda.",
                "В 4 раза меньше памяти под текстуры на GPU без BC; с небольшой потерей качества.",
                "BC 非対応の GPU でテクスチャメモリが 4 分の 1 に。わずかに劣化します。",
                "BC를 지원하지 않는 GPU에서 텍스처 메모리가 4분의 1로 줄어듭니다. 약간 손실이 있습니다.",
                "在不支持 BC 的 GPU 上纹理内存减少至 1/4；略有损失。",
                "在不支援 BC 的 GPU 上紋理記憶體減少至 1/4；略有損失。");
        put("mip_t", "Texture mip skip", "Saut de mip des textures", "Textur-Mip überspringen", "Salto mip delle texture",
                "Omitir mip de texturas", "Pular mip de texturas", "Пропуск MIP текстур", "テクスチャ MIP スキップ",
                "텍스처 밉 건너뛰기", "跳过纹理 Mip", "略過紋理 Mip");
        put("mip_n",
                "Big textures load without their most detailed level: about 75% less texture data, softer up close. Performance mode turns it on on GPUs without BC support.",
                "Les grandes textures se chargent sans leur niveau le plus détaillé : environ 75 % de données en moins, plus flou de près. Le mode performance l'active sur les GPU sans BC.",
                "Große Texturen werden ohne ihre detaillierteste Stufe geladen: etwa 75 % weniger Texturdaten, aus der Nähe weicher. Der Leistungsmodus schaltet es auf GPUs ohne BC ein.",
                "Le texture grandi si caricano senza il livello più dettagliato: circa il 75% di dati in meno, più morbide da vicino. La modalità prestazioni lo attiva sulle GPU senza BC.",
                "Las texturas grandes se cargan sin su nivel más detallado: un 75 % menos de datos, más suaves de cerca. El modo rendimiento lo activa en GPU sin BC.",
                "Texturas grandes carregam sem o nível mais detalhado: cerca de 75% menos dados, mais suaves de perto. O modo desempenho liga isso em GPUs sem BC.",
                "Большие текстуры загружаются без самого детального уровня: примерно на 75% меньше данных, вблизи мягче. Режим производительности включает это на GPU без BC.",
                "大きなテクスチャを最も詳細なレベルなしで読み込みます：データ量は約 75% 減、近くでは少しぼやけます。BC 非対応 GPU ではパフォーマンスモードでオンになります。",
                "큰 텍스처를 가장 세밀한 단계 없이 불러옵니다: 텍스처 데이터 약 75% 감소, 가까이서는 조금 흐립니다. BC를 지원하지 않는 GPU에서는 성능 모드가 이를 켭니다.",
                "大纹理不加载最精细的一级：纹理数据减少约 75%，近看略模糊。在不支持 BC 的 GPU 上，性能模式会将其开启。",
                "大型紋理不載入最精細的一級：紋理資料減少約 75%，近看略模糊。在不支援 BC 的 GPU 上，效能模式會將其開啟。");
        put("malib_t", "Tile-GPU barriers", "Barrières GPU à tuiles",
                "Kachel-GPU-Barrieren", "Barriere GPU a tile",
                "Barreras para GPU por mosaicos", "Barreiras para GPU em blocos",
                "Барьеры для плиточных GPU", "タイル GPU 用バリア", "타일 GPU 배리어",
                "分块 GPU 屏障", "分塊 GPU 屏障");
        put("malib_n", "Lets GPUs like Mali overlap rendering passes. Turn off if effects flicker or go missing.",
                "Permet aux GPU comme Mali de chevaucher les passes de rendu. Désactivez si des effets clignotent ou disparaissent.",
                "Lässt GPUs wie Mali Renderdurchläufe überlappen. Ausschalten, wenn Effekte flackern oder fehlen.",
                "Permette alle GPU come Mali di sovrapporre i passaggi di rendering. Disattiva se gli effetti sfarfallano o spariscono.",
                "Permite a GPU como Mali solapar pasadas de renderizado. Desactívalo si los efectos parpadean o desaparecen.",
                "Permite que GPUs como Mali sobreponham passagens de renderização. Desligue se efeitos piscarem ou sumirem.",
                "Позволяет GPU вроде Mali совмещать проходы отрисовки. Выключите, если эффекты мерцают или пропадают.",
                "Mali などの GPU で描画パスを重ねて実行します。エフェクトがちらつく・消える場合はオフにしてください。",
                "Mali 같은 GPU가 렌더링 패스를 겹쳐 실행합니다. 효과가 깜박이거나 사라지면 끄세요.",
                "让 Mali 等 GPU 重叠执行渲染通道。如果特效闪烁或消失，请关闭。",
                "讓 Mali 等 GPU 重疊執行繪製通道。如果特效閃爍或消失，請關閉。");
        put("turbo_t", "Mali Tile Turbo", "Mali Tile Turbo",
                "Mali Tile Turbo", "Mali Tile Turbo", "Mali Tile Turbo",
                "Mali Tile Turbo", "Mali Tile Turbo", "Mali Tile Turbo",
                "Mali Tile Turbo", "Mali Tile Turbo", "Mali Tile Turbo");
        put("turbo_n", "Mali GPUs only: lighter GPU synchronisation between rendering steps, which may raise the frame rate. Turn off if anything flickers, goes black or goes missing.",
                "GPU Mali uniquement : synchronisation GPU allégée entre les étapes de rendu, ce qui peut augmenter les images par seconde. Désactivez si quelque chose clignote, devient noir ou disparaît.",
                "Nur Mali-GPUs: leichtere GPU-Synchronisierung zwischen den Renderschritten, kann die Bildrate erhöhen. Ausschalten, wenn etwas flackert, schwarz wird oder fehlt.",
                "Solo GPU Mali: sincronizzazione GPU più leggera tra le fasi di rendering, può aumentare i fotogrammi al secondo. Disattiva se qualcosa sfarfalla, diventa nero o scompare.",
                "Solo GPU Mali: sincronización de GPU más ligera entre los pasos de renderizado, puede aumentar los fotogramas por segundo. Desactívalo si algo parpadea, se vuelve negro o desaparece.",
                "Somente GPUs Mali: sincronização de GPU mais leve entre as etapas de renderização, pode aumentar os quadros por segundo. Desligue se algo piscar, ficar preto ou sumir.",
                "Только GPU Mali: облегчённая синхронизация GPU между этапами отрисовки, может повысить частоту кадров. Выключите, если что-то мерцает, чернеет или пропадает.",
                "Mali GPU のみ：描画ステップ間の GPU 同期を軽くし、フレームレートが上がる場合があります。ちらつき・黒くなる・消える場合はオフにしてください。",
                "Mali GPU 전용: 렌더링 단계 사이의 GPU 동기화를 가볍게 하여 프레임 속도가 오를 수 있습니다. 깜박이거나 검게 되거나 사라지면 끄세요.",
                "仅限 Mali GPU：减轻渲染步骤之间的 GPU 同步，可能提高帧率。如果画面闪烁、变黑或消失，请关闭。",
                "僅限 Mali GPU：減輕繪製步驟之間的 GPU 同步，可能提高影格率。如果畫面閃爍、變黑或消失，請關閉。");
        put("ldepth_t",
                "Late depth copy",
                "Copie de profondeur différée",
                "Verzögerte Tiefenkopie",
                "Copia di profondità ritardata",
                "Copia de profundidad diferida",
                "Cópia de profundidade adiada",
                "Отложенная копия глубины",
                "深度コピーの遅延",
                "깊이 복사 지연",
                "延迟深度复制",
                "延遲深度複製");
        put("ldepth_n",
                "Effects that read the depth (soft particles, fog) use the copy made when the scene pass ends instead of interrupting it once a frame. Faster on Mali and other tiling GPUs; particle edges may look slightly off in fast camera motion.",
                "Les effets qui lisent la profondeur (particules douces, brouillard) utilisent la copie faite à la fin de la passe de la scène au lieu de l'interrompre une fois par image. Plus rapide sur Mali et les autres GPU à tuiles ; les bords des particules peuvent être légèrement faux lors de mouvements rapides de la caméra.",
                "Effekte, die die Tiefe lesen (weiche Partikel, Nebel), nutzen die Kopie vom Ende des Szenendurchgangs, statt ihn einmal pro Bild zu unterbrechen. Schneller auf Mali und anderen Tile-GPUs; Partikelränder können bei schnellen Kameraschwenks leicht falsch wirken.",
                "Gli effetti che leggono la profondità (particelle morbide, nebbia) usano la copia fatta alla fine del passaggio della scena invece di interromperlo una volta per fotogramma. Più veloce su Mali e altre GPU a tile; i bordi delle particelle possono apparire leggermente errati con movimenti rapidi della telecamera.",
                "Los efectos que leen la profundidad (partículas suaves, niebla) usan la copia hecha al terminar el pase de la escena en lugar de interrumpirlo una vez por fotograma. Más rápido en Mali y otras GPU por teselas; los bordes de las partículas pueden verse algo mal con movimientos rápidos de cámara.",
                "Efeitos que leem a profundidade (partículas suaves, névoa) usam a cópia feita ao fim do passe da cena em vez de interrompê-lo uma vez por quadro. Mais rápido em Mali e outras GPUs por blocos; as bordas das partículas podem parecer um pouco erradas em movimentos rápidos de câmera.",
                "Эффекты, читающие глубину (мягкие частицы, туман), используют копию, сделанную в конце прохода сцены, вместо его прерывания раз в кадр. Быстрее на Mali и других тайловых GPU; края частиц могут слегка искажаться при быстром движении камеры.",
                "深度を読むエフェクト (ソフトパーティクル、霧) が、毎フレームシーンの描画を中断する代わりに、描画の終わりに作ったコピーを使います。Mali などのタイル型 GPU で速くなります。カメラを素早く動かすとパーティクルの縁が少しずれることがあります。",
                "깊이를 읽는 효과(소프트 파티클, 안개)가 매 프레임 장면 패스를 중단하는 대신 패스가 끝날 때 만든 사본을 사용합니다. Mali 등 타일 방식 GPU에서 더 빠릅니다. 카메라를 빠르게 움직이면 파티클 가장자리가 약간 어긋날 수 있습니다.",
                "读取深度的效果（软粒子、雾）使用场景渲染结束时制作的副本，而不是每帧中断一次渲染。在 Mali 等分块渲染 GPU 上更快；快速转动镜头时粒子边缘可能略有偏差。",
                "讀取深度的效果（軟粒子、霧）使用場景繪製結束時製作的副本，而不是每幀中斷一次繪製。在 Mali 等分塊繪製 GPU 上更快；快速轉動鏡頭時粒子邊緣可能略有偏差。");
        put("aspect_t", "Aspect ratio (experimental)", "Format d'image (expérimental)",
                "Seitenverhältnis (experimentell)", "Proporzioni (sperimentale)", "Relación de aspecto (experimental)",
                "Proporção de tela (experimental)", "Соотношение сторон (экспериментально)", "アスペクト比（試験的）",
                "화면 비율(실험적)", "宽高比（实验性）", "長寬比（實驗性）");
        put("aspect_n",
                "16:9 is the game's own. Fill screen widens (or narrows) the view to the screen's shape. Changes at the next start.",
                "16:9 est le format du jeu. Plein écran élargit (ou rétrécit) la vue à la forme de l'écran. S'applique au prochain lancement.",
                "16:9 ist das Format des Spiels. Bildschirm füllen verbreitert (oder verengt) die Ansicht auf die Bildschirmform. Wirkt beim nächsten Start.",
                "16:9 è quello del gioco. Riempi schermo allarga (o restringe) la vista alla forma dello schermo. Si applica al prossimo avvio.",
                "16:9 es el del juego. Llenar pantalla ensancha (o estrecha) la vista a la forma de la pantalla. Se aplica en el próximo inicio.",
                "16:9 é o do jogo. Preencher tela alarga (ou estreita) a visão para o formato da tela. Aplica no próximo início.",
                "16:9 — родной формат игры. «Во весь экран» расширяет (или сужает) обзор под форму экрана. Применяется при следующем запуске.",
                "16:9 はゲーム本来の比率です。「全画面」は画面の形に合わせて視野を広げ（または狭め）ます。次回起動時に反映されます。",
                "16:9는 게임 본래 비율입니다. 전체 화면은 화면 모양에 맞게 시야를 넓히거나 좁힙니다. 다음 시작 시 적용됩니다.",
                "16:9 为游戏原始比例。「填满屏幕」会按屏幕形状加宽（或收窄）视野。下次启动时生效。",
                "16:9 為遊戲原始比例。「填滿螢幕」會依螢幕形狀加寬（或縮窄）視野。下次啟動時生效。");
        put("aspect_fill", "Fill screen", "Plein écran", "Bildschirm füllen", "Riempi schermo", "Llenar pantalla",
                "Preencher tela", "Во весь экран", "全画面", "전체 화면", "填满屏幕", "填滿螢幕");
        put("scale_t", "Render scale", "Échelle de rendu", "Renderskalierung", "Scala di rendering",
                "Escala de renderizado", "Escala de renderização", "Масштаб рендеринга", "レンダリングスケール", "렌더링 배율",
                "渲染比例", "渲染比例");
        put("scale_n",
                "Draws the game at a lower resolution for more speed; the picture is enlarged to fit the screen. Changes at the next start.",
                "Dessine le jeu à une résolution plus basse pour gagner en vitesse ; l'image est agrandie pour remplir l'écran. S'applique au prochain lancement.",
                "Berechnet das Spiel in niedrigerer Auflösung für mehr Tempo; das Bild wird auf den Bildschirm vergrößert. Wirkt beim nächsten Start.",
                "Disegna il gioco a una risoluzione più bassa per più velocità; l'immagine viene ingrandita per riempire lo schermo. Si applica al prossimo avvio.",
                "Dibuja el juego a menor resolución para ganar velocidad; la imagen se amplía para llenar la pantalla. Se aplica en el próximo inicio.",
                "Desenha o jogo em resolução menor para ganhar velocidade; a imagem é ampliada para caber na tela. Aplica no próximo início.",
                "Рисует игру в меньшем разрешении для скорости; картинка растягивается на экран. Применяется при следующем запуске.",
                "より低い解像度で描画して速度を上げます。映像は画面に合わせて拡大されます。次回起動時に反映されます。",
                "더 낮은 해상도로 그려 속도를 높이며, 화면은 크기에 맞게 확대됩니다. 다음 시작 시 적용됩니다.",
                "以较低分辨率绘制游戏以提高速度，画面会放大以适应屏幕。下次启动时生效。", "以較低解析度繪製遊戲以提升速度，畫面會放大以符合螢幕。下次啟動時生效。");
        put("scale_res", "Render resolution: %d × %d", "Résolution de rendu : %d × %d", "Renderauflösung: %d × %d",
                "Risoluzione di rendering: %d × %d", "Resolución de renderizado: %d × %d",
                "Resolução de renderização: %d × %d", "Разрешение рендеринга: %d × %d", "レンダリング解像度：%d × %d",
                "렌더링 해상도: %d × %d", "渲染分辨率：%d × %d", "渲染解析度：%d × %d");
        put("keep_t", "Keep running in the background", "Continuer en arrière-plan", "Im Hintergrund weiterlaufen",
                "Resta attivo in background", "Mantener en segundo plano", "Manter em segundo plano",
                "Работать в фоне", "バックグラウンドで維持", "백그라운드에서 유지", "在后台保持运行", "在背景保持執行");
        put("keep_n", "Shows a \"DSR Native is running\" notification while you play. Without it, Android often closes the game when you switch to another app or go to the home screen, and it starts over from the title screen. With it, Android keeps the paused game far more often. The game stays paused in the background.",
                "Affiche une notification « DSR Native est en cours d'exécution » pendant que vous jouez. Sans elle, Android ferme souvent le jeu quand vous passez à une autre application ou à l'écran d'accueil, et il redémarre à l'écran titre. Avec elle, Android garde bien plus souvent le jeu en pause. Le jeu reste en pause en arrière-plan.",
                "Zeigt beim Spielen die Benachrichtigung „DSR Native läuft“. Ohne sie schließt Android das Spiel oft, wenn du zu einer anderen App oder zum Startbildschirm wechselst, und es beginnt wieder beim Titelbildschirm. Mit ihr behält Android das pausierte Spiel weit öfter. Im Hintergrund bleibt das Spiel pausiert.",
                "Mostra una notifica \"DSR Native è in esecuzione\" mentre giochi. Senza, Android chiude spesso il gioco quando passi a un'altra app o alla schermata Home, e riparte dalla schermata del titolo. Con la notifica, Android conserva molto più spesso il gioco in pausa. In background il gioco resta in pausa.",
                "Muestra una notificación \"DSR Native se está ejecutando\" mientras juegas. Sin ella, Android suele cerrar el juego al cambiar a otra app o a la pantalla de inicio, y vuelve a empezar en la pantalla de título. Con ella, Android conserva el juego en pausa mucho más a menudo. En segundo plano el juego sigue en pausa.",
                "Mostra uma notificação \"DSR Native está em execução\" enquanto você joga. Sem ela, o Android costuma fechar o jogo quando você troca de app ou vai para a tela inicial, e ele recomeça na tela de título. Com ela, o Android mantém o jogo pausado com muito mais frequência. Em segundo plano o jogo fica pausado.",
                "Пока вы играете, показывает уведомление «DSR Native работает». Без него Android часто закрывает игру, когда вы переключаетесь на другое приложение или на главный экран, и она начинается заново с титульного экрана. С ним Android гораздо чаще сохраняет игру на паузе. В фоне игра остаётся на паузе.",
                "プレイ中に「DSR Native を実行中」の通知を表示します。通知がないと、別のアプリやホーム画面に切り替えたときに Android がゲームを終了することが多く、タイトル画面からやり直しになります。通知があると、一時停止したゲームが保持されやすくなります。バックグラウンドではゲームは一時停止したままです。",
                "플레이 중 \"DSR Native 실행 중\" 알림을 표시합니다. 알림이 없으면 다른 앱이나 홈 화면으로 전환할 때 Android가 게임을 종료하는 경우가 많아 타이틀 화면부터 다시 시작됩니다. 알림이 있으면 일시 정지된 게임이 훨씬 자주 유지됩니다. 백그라운드에서 게임은 일시 정지 상태로 유지됩니다.",
                "游戏时显示“DSR Native 正在运行”通知。没有它时，切换到其他应用或回到主屏幕后，Android 经常会关闭游戏，回来时会从标题画面重新开始。有了它，Android 会更常保留暂停中的游戏。游戏在后台时保持暂停。",
                "遊戲時顯示「DSR Native 正在執行」通知。沒有它時，切換到其他應用程式或回到主畫面後，Android 常會關閉遊戲，回來時會從標題畫面重新開始。有了它，Android 會更常保留暫停中的遊戲。遊戲在背景時保持暫停。");
        put("keep_channel", "Game running", "Jeu en cours", "Spiel läuft", "Gioco in esecuzione", "Juego en ejecución",
                "Jogo em execução", "Игра запущена", "ゲーム実行中", "게임 실행 중", "游戏运行中", "遊戲執行中");
        put("keep_running", "DSR Native is running", "DSR Native est en cours d'exécution", "DSR Native läuft",
                "DSR Native è in esecuzione", "DSR Native se está ejecutando", "DSR Native está em execução",
                "DSR Native работает", "DSR Native を実行中", "DSR Native 실행 중", "DSR Native 正在运行",
                "DSR Native 正在執行");
        put("keep_text", "Keeps your game from being closed in the background. Tap to return.",
                "Évite que le jeu soit fermé en arrière-plan. Touchez pour revenir.",
                "Verhindert, dass das Spiel im Hintergrund geschlossen wird. Tippen zum Zurückkehren.",
                "Evita che il gioco venga chiuso in background. Tocca per tornare.",
                "Evita que el juego se cierre en segundo plano. Toca para volver.",
                "Evita que o jogo seja fechado em segundo plano. Toque para voltar.",
                "Не даёт закрыть игру в фоне. Нажмите, чтобы вернуться.",
                "バックグラウンドでゲームが終了されるのを防ぎます。タップで戻ります。",
                "백그라운드에서 게임이 종료되지 않도록 합니다. 탭하여 돌아가기.",
                "防止游戏在后台被关闭。点按返回。", "防止遊戲在背景被關閉。點按返回。");
        put("logs_t", "Detailed diagnostic files", "Fichiers de diagnostic détaillés", "Ausführliche Diagnosedateien",
                "File di diagnostica dettagliati", "Archivos de diagnóstico detallados",
                "Arquivos de diagnóstico detalhados", "Подробные файлы диагностики", "詳細な診断ファイル",
                "상세 진단 파일", "详细诊断文件", "詳細診斷檔案");
        put("logs_n", "Off: each start writes a log file and a system log file to Download/DSRNative/logs, and only the 10 newest starts' files are kept. On: also a shader dump and automatic frame captures, all kept (turn on when reporting a problem).",
                "Désactivé : chaque lancement écrit un fichier journal et un journal système dans Download/DSRNative/logs, et seuls les fichiers des 10 derniers lancements sont conservés. Activé : aussi un export des shaders et des captures d'image automatiques, tous conservés (à activer pour signaler un problème).",
                "Aus: Jeder Start schreibt eine Logdatei und ein Systemlog nach Download/DSRNative/logs, nur die Dateien der 10 neuesten Starts bleiben. An: zusätzlich ein Shader-Dump und automatische Bildaufnahmen, alle bleiben (zum Melden eines Problems einschalten).",
                "Disattivato: ogni avvio scrive un file di log e un log di sistema in Download/DSRNative/logs e si conservano solo i file degli ultimi 10 avvii. Attivato: anche un dump degli shader e catture automatiche dei fotogrammi, tutti conservati (da attivare per segnalare un problema).",
                "Desactivado: cada inicio escribe un archivo de registro y un registro del sistema en Download/DSRNative/logs y solo se conservan los archivos de los 10 inicios más recientes. Activado: también un volcado de shaders y capturas de fotogramas automáticas, todo conservado (actívalo para informar de un problema).",
                "Desligado: cada início grava um arquivo de log e um log do sistema em Download/DSRNative/logs, e só os arquivos dos 10 inícios mais recentes são mantidos. Ligado: também um dump de shaders e capturas de quadro automáticas, tudo mantido (ligue ao relatar um problema).",
                "Выкл.: при каждом запуске пишутся файл журнала и системный журнал в Download/DSRNative/logs, хранятся только файлы 10 последних запусков. Вкл.: также дамп шейдеров и автоматические снимки кадров, всё сохраняется (включите, чтобы сообщить о проблеме).",
                "オフ：起動ごとにログファイルとシステムログを Download/DSRNative/logs に書き込み、最新 10 回分の起動のファイルだけを残します。オン：シェーダーダンプと自動フレームキャプチャも書き込み、すべて残します（問題を報告するときにオンにしてください）。",
                "끄기: 시작할 때마다 Download/DSRNative/logs에 로그 파일과 시스템 로그를 쓰고, 최근 10번 시작한 파일만 남깁니다. 켜기: 셰이더 덤프와 자동 프레임 캡처도 쓰며 모두 남깁니다(문제를 보고할 때 켜세요).",
                "关：每次启动在 Download/DSRNative/logs 写入一个日志文件和系统日志，只保留最近 10 次启动的文件。开：另外写入着色器转储和自动帧捕获，全部保留（报告问题时请打开）。",
                "關：每次啟動在 Download/DSRNative/logs 寫入一個記錄檔和系統記錄，只保留最近 10 次啟動的檔案。開：另外寫入著色器傾印和自動畫面擷取，全部保留（回報問題時請開啟）。");
        put("skip_t", "Skip intro logos", "Passer les logos d'introduction", "Intro-Logos überspringen",
                "Salta i loghi iniziali", "Omitir logotipos de inicio", "Pular logotipos de abertura",
                "Пропускать заставки с логотипами", "起動時のロゴをスキップ", "시작 로고 건너뛰기", "跳过开场标志",
                "略過開場標誌");
        put("skip_n", "Goes straight to the title screen without the company logos. Changes at the next start.",
                "Passe directement à l'écran titre, sans les logos des studios. S'applique au prochain lancement.",
                "Direkt zum Titelbildschirm, ohne die Firmenlogos. Gilt ab dem nächsten Start.",
                "Va direttamente alla schermata del titolo senza i loghi delle aziende. Si applica al prossimo avvio.",
                "Va directamente a la pantalla de título sin los logotipos de las compañías. Se aplica en el próximo inicio.",
                "Vai direto para a tela de título sem os logotipos das empresas. Vale a partir da próxima abertura.",
                "Сразу переходит к титульному экрану без логотипов компаний. Применяется при следующем запуске.",
                "会社ロゴを表示せずにタイトル画面へ進みます。次回の起動時に反映されます。",
                "회사 로고 없이 바로 타이틀 화면으로 넘어갑니다. 다음 실행 시 적용됩니다.",
                "不显示公司标志，直接进入标题画面。下次启动时生效。",
                "不顯示公司標誌，直接進入標題畫面。下次啟動時生效。");
        put("fpscounter_t", "FPS counter", "Compteur d'IPS", "FPS-Anzeige", "Contatore FPS", "Contador de FPS",
                "Contador de FPS", "Счётчик FPS", "FPS カウンター", "FPS 표시", "FPS 计数器", "FPS 計數器");
        put("fpscounter_n",
                "Shows the frame rate at the top of the screen. Drawn by Android over the game, so it costs no frames.",
                "Affiche les images par seconde en haut de l'écran. Dessiné par Android par-dessus le jeu, il ne coûte aucune image.",
                "Zeigt die Bildrate oben am Bildschirm. Android zeichnet sie über das Spiel, das kostet keine Bilder.",
                "Mostra il frame rate in alto sullo schermo. È disegnato da Android sopra il gioco, quindi non costa frame.",
                "Muestra los FPS en la parte superior. Android lo dibuja sobre el juego, así que no cuesta fotogramas.",
                "Mostra o FPS no topo da tela. É desenhado pelo Android sobre o jogo, então não custa quadros.",
                "Показывает частоту кадров вверху экрана. Рисуется Android поверх игры, поэтому не отнимает кадров.",
                "画面上部にフレームレートを表示します。Android がゲームの上に描くため、フレームを消費しません。",
                "화면 위쪽에 프레임 속도를 표시합니다. Android가 게임 위에 그리므로 프레임을 소모하지 않습니다.",
                "在屏幕顶部显示帧率。由 Android 绘制在游戏之上，不会占用帧数。", "在螢幕頂端顯示影格率。由 Android 繪製於遊戲上層，不會占用影格。");
        put("sec_rumble", "Vibration", "Vibration", "Vibration", "Vibrazione", "Vibración", "Vibração", "Вибрация",
                "振動", "진동", "振动", "震動");
        put("rumble_t", "Controller vibration", "Vibration de la manette", "Controller-Vibration",
                "Vibrazione del controller", "Vibración del mando", "Vibração do controle", "Вибрация геймпада",
                "コントローラーの振動", "컨트롤러 진동", "手柄振动", "控制器震動");
        put("rumble_n", "The game's rumble on your controller's motors, or on the phone's when the controller has none.",
                "Les vibrations du jeu sur les moteurs de la manette, ou sur ceux du téléphone si elle n'en a pas.",
                "Die Vibration des Spiels über die Motoren des Controllers oder, falls er keine hat, des Telefons.",
                "La vibrazione del gioco sui motori del controller, o su quello del telefono se il controller non ne ha.",
                "La vibración del juego en los motores del mando, o en el del teléfono si el mando no tiene.",
                "A vibração do jogo nos motores do controle, ou no do telefone se o controle não tiver.",
                "Вибрация игры на моторах геймпада или на моторе телефона, если у геймпада их нет.",
                "ゲームの振動をコントローラーのモーターで再生します（モーターがない場合はスマホで）。",
                "게임의 진동을 컨트롤러 모터로 재생합니다(모터가 없으면 휴대폰으로).",
                "在手柄的马达上播放游戏振动（手柄没有马达时使用手机马达）。",
                "在控制器的馬達上播放遊戲震動（控制器沒有馬達時使用手機馬達）。");
        put("rumble_s", "Vibration strength", "Intensité des vibrations", "Vibrationsstärke", "Intensità vibrazione",
                "Intensidad de vibración", "Intensidade da vibração", "Сила вибрации", "振動の強さ", "진동 세기", "振动强度",
                "震動強度");
        put("bright_t", "Brightness", "Luminosité", "Helligkeit", "Luminosità", "Brillo", "Brilho", "Яркость", "明るさ",
                "밝기", "亮度", "亮度");
        put("bright_def", "Default", "Par défaut", "Standard", "Predefinita", "Predeterminado", "Padrão",
                "По умолчанию", "既定", "기본값", "默认", "預設");
        put("bright_more", "Brighter", "Plus clair", "Heller", "Più luminosa", "Más brillo", "Mais claro", "Ярче",
                "明るめ", "더 밝게", "更亮", "更亮");
        put("present_t", "Frame presentation", "Présentation des images", "Bildausgabe", "Presentazione dei frame",
                "Presentación de fotogramas", "Apresentação de quadros", "Вывод кадров", "フレーム表示方式", "프레임 표시 방식",
                "画面呈现方式", "畫面呈現方式");
        put("present_mailbox", "Low latency", "Faible latence", "Geringe Latenz", "Bassa latenza", "Baja latencia",
                "Baixa latência", "Низкая задержка", "低遅延", "낮은 지연", "低延迟", "低延遲");
        put("present_vsync", "V-sync", "V-sync", "V-Sync", "V-sync", "V-sync", "V-sync", "Верт. синхронизация",
                "垂直同期", "수직 동기화", "垂直同步", "垂直同步");
        put("sec_controls", "Controller", "Manette", "Controller", "Controller", "Mando", "Controle", "Геймпад",
                "コントローラー", "컨트롤러", "手柄", "手把");
        put("swap_t", "Swap A / B and X / Y inputs", "Inverser A / B et X / Y", "A / B und X / Y tauschen",
                "Scambia A / B e X / Y", "Intercambiar A / B y X / Y", "Trocar A / B e X / Y", "Поменять A / B и X / Y",
                "A / B と X / Y を入れ替える", "A / B와 X / Y 바꾸기", "交换 A / B 与 X / Y", "交換 A / B 與 X / Y");
        put("swap_n", "Swaps the A/B and X/Y inputs on your controller.",
                "Inverse les entrées A/B et X/Y de votre manette.",
                "Tauscht die Eingaben A/B und X/Y deines Controllers.",
                "Scambia gli input A/B e X/Y del controller.",
                "Intercambia las entradas A/B y X/Y de tu mando.",
                "Troca as entradas A/B e X/Y do seu controle.",
                "Меняет местами кнопки A/B и X/Y на вашем контроллере.",
                "コントローラーの A/B と X/Y の入力を入れ替えます。",
                "컨트롤러의 A/B와 X/Y 입력을 서로 바꿉니다.",
                "交换控制器上的 A/B 与 X/Y 输入。",
                "交換控制器上的 A/B 與 X/Y 輸入。");
        put("sec_folder", "Game folder", "Dossier du jeu", "Spielordner", "Cartella del gioco", "Carpeta del juego",
                "Pasta do jogo", "Папка игры", "ゲームフォルダー", "게임 폴더", "游戏文件夹", "遊戲資料夾");
        put("folder_inuse", "Game files in use: %s", "Fichiers du jeu utilisés : %s", "Verwendete Spieldateien: %s",
                "File di gioco in uso: %s", "Archivos del juego en uso: %s", "Arquivos do jogo em uso: %s",
                "Используемые файлы игры: %s", "使用中のゲームファイル：%s", "사용 중인 게임 파일: %s", "正在使用的游戏文件：%s",
                "使用中的遊戲檔案：%s");
        put("folder_note",
                "The app looks in %s first. If the game is not there, it uses the folder chosen here (or asks for one).",
                "L'application cherche d'abord dans %s. Si le jeu n'y est pas, elle utilise le dossier choisi ici (ou en demande un).",
                "Die App sucht zuerst in %s. Ist das Spiel dort nicht, nutzt sie den hier gewählten Ordner (oder fragt nach einem).",
                "L'app cerca prima in %s. Se il gioco non c'è, usa la cartella scelta qui (o ne chiede una).",
                "La aplicación busca primero en %s. Si el juego no está ahí, usa la carpeta elegida aquí (o pide una).",
                "O app procura primeiro em %s. Se o jogo não estiver lá, usa a pasta escolhida aqui (ou pede uma).",
                "Приложение сначала ищет в %s. Если игры там нет, используется выбранная здесь папка (или приложение попросит её выбрать).",
                "アプリはまず %s を探します。そこにゲームがない場合は、ここで選んだフォルダーを使用します（またはフォルダーを尋ねます）。",
                "앱은 먼저 %s에서 찾습니다. 게임이 없으면 여기서 선택한 폴더를 사용합니다(또는 폴더를 묻습니다).",
                "应用会先在 %s 中查找。如果游戏不在那里，则使用此处选择的文件夹（或请你选择一个）。",
                "應用程式會先在 %s 中尋找。若遊戲不在那裡，則使用此處選擇的資料夾（或請你選擇一個）。");
        put("folder_chosen", "Chosen folder: %s", "Dossier choisi : %s", "Gewählter Ordner: %s", "Cartella scelta: %s",
                "Carpeta elegida: %s", "Pasta escolhida: %s", "Выбранная папка: %s", "選択したフォルダー：%s",
                "선택한 폴더: %s", "已选择的文件夹：%s", "已選擇的資料夾：%s");
        put("folder_pick", "Choose another game folder…", "Choisir un autre dossier de jeu…",
                "Anderen Spielordner wählen…", "Scegli un'altra cartella di gioco…", "Elegir otra carpeta del juego…",
                "Escolher outra pasta do jogo…", "Выбрать другую папку игры…", "別のゲームフォルダーを選ぶ…",
                "다른 게임 폴더 선택…", "选择其他游戏文件夹…", "選擇其他遊戲資料夾…");
        put("install_pkg", "Install game or update from .nsp / .xci…", "Installer le jeu ou une mise à jour (.nsp / .xci)…",
                "Spiel oder Update aus .nsp / .xci installieren…", "Installa gioco o aggiornamento da .nsp / .xci…",
                "Instalar juego o actualización desde .nsp / .xci…", "Instalar jogo ou atualização de .nsp / .xci…",
                "Установить игру или обновление из .nsp / .xci…", ".nsp / .xci からゲームまたは更新をインストール…",
                ".nsp / .xci에서 게임 또는 업데이트 설치…", "从 .nsp / .xci 安装游戏或更新…", "從 .nsp / .xci 安裝遊戲或更新…");
        put("install_n",
                "Select the game's .nsp / .xci (and its update), or only the update (1.0.3) to update the game in this folder. Needs your Switch's prod.keys. Used from the next start.",
                "Sélectionnez le .nsp / .xci du jeu (et sa mise à jour), ou seulement la mise à jour (1.0.3) pour mettre à jour le jeu de ce dossier. Nécessite le prod.keys de votre Switch. Utilisé au prochain lancement.",
                "Wähle die .nsp / .xci des Spiels (und das Update) oder nur das Update (1.0.3), um das Spiel in diesem Ordner zu aktualisieren. Benötigt die prod.keys deiner Switch. Gilt ab dem nächsten Start.",
                "Seleziona il .nsp / .xci del gioco (e l'aggiornamento), o solo l'aggiornamento (1.0.3) per aggiornare il gioco in questa cartella. Servono le prod.keys della tua Switch. Usato dal prossimo avvio.",
                "Selecciona el .nsp / .xci del juego (y su actualización), o solo la actualización (1.0.3) para actualizar el juego de esta carpeta. Necesita el prod.keys de tu Switch. Se usa desde el próximo inicio.",
                "Selecione o .nsp / .xci do jogo (e a atualização), ou só a atualização (1.0.3) para atualizar o jogo desta pasta. Precisa do prod.keys do seu Switch. Vale a partir do próximo início.",
                "Выберите .nsp / .xci игры (и обновление) или только обновление (1.0.3), чтобы обновить игру в этой папке. Нужен prod.keys вашей Switch. Применяется со следующего запуска.",
                "ゲームの .nsp / .xci（と更新データ）、またはこのフォルダーのゲームを更新する場合は更新データ（1.0.3）のみを選択します。Switch の prod.keys が必要です。次回起動時から使用されます。",
                "게임의 .nsp / .xci(및 업데이트)를 선택하거나, 이 폴더의 게임을 업데이트하려면 업데이트(1.0.3)만 선택하세요. Switch의 prod.keys가 필요합니다. 다음 시작부터 사용됩니다.",
                "选择游戏的 .nsp / .xci（及其更新），或仅选择更新（1.0.3）来更新此文件夹中的游戏。需要你的 Switch 的 prod.keys。下次启动时生效。",
                "選擇遊戲的 .nsp / .xci（及其更新），或僅選擇更新（1.0.3）來更新此資料夾中的遊戲。需要你的 Switch 的 prod.keys。下次啟動時生效。");
        put("saved_in", "Settings are saved in %s", "Les paramètres sont enregistrés dans %s",
                "Einstellungen werden in %s gespeichert", "Le impostazioni sono salvate in %s",
                "Los ajustes se guardan en %s", "As configurações são salvas em %s", "Настройки сохраняются в %s",
                "設定は %s に保存されます", "설정은 %s에 저장됩니다", "设置保存在 %s", "設定儲存在 %s");
        put("no_fm_t", "No file manager", "Aucun gestionnaire de fichiers", "Kein Dateimanager", "Nessun file manager",
                "No hay gestor de archivos", "Nenhum gerenciador de arquivos", "Нет файлового менеджера",
                "ファイルマネージャーがありません", "파일 관리자가 없습니다", "没有文件管理器", "沒有檔案管理員");
        put("no_fm", "No app is available to choose a folder.", "Aucune application ne permet de choisir un dossier.",
                "Keine App zum Auswählen eines Ordners verfügbar.", "Nessuna app disponibile per scegliere una cartella.",
                "No hay ninguna aplicación para elegir una carpeta.", "Nenhum app disponível para escolher uma pasta.",
                "Нет приложения для выбора папки.", "フォルダーを選択できるアプリがありません。", "폴더를 선택할 수 있는 앱이 없습니다.",
                "没有可用于选择文件夹的应用。", "沒有可用來選擇資料夾的應用程式。");
        put("folder_set", "Game folder set to %s.\n\nIt is used from the next start whenever the game is not in %s.",
                "Dossier du jeu défini sur %s.\n\nIl sera utilisé dès le prochain lancement si le jeu n'est pas dans %s.",
                "Spielordner auf %s gesetzt.\n\nEr wird ab dem nächsten Start verwendet, wenn das Spiel nicht in %s liegt.",
                "Cartella del gioco impostata su %s.\n\nVerrà usata dal prossimo avvio se il gioco non è in %s.",
                "Carpeta del juego establecida en %s.\n\nSe usará desde el próximo inicio cuando el juego no esté en %s.",
                "Pasta do jogo definida como %s.\n\nEla será usada a partir do próximo início quando o jogo não estiver em %s.",
                "Папка игры: %s.\n\nОна будет использоваться со следующего запуска, если игры нет в %s.",
                "ゲームフォルダーを %s に設定しました。\n\n次回起動時から、%s にゲームがない場合に使用されます。",
                "게임 폴더를 %s(으)로 설정했습니다.\n\n다음 시작부터 %s에 게임이 없을 때 사용됩니다.",
                "游戏文件夹已设为 %s。\n\n从下次启动起，当游戏不在 %s 中时将使用它。", "遊戲資料夾已設為 %s。\n\n從下次啟動起，當遊戲不在 %s 中時將使用它。");
        put("incomplete_t", "Game files incomplete", "Fichiers du jeu incomplets", "Spieldateien unvollständig",
                "File di gioco incompleti", "Archivos del juego incompletos", "Arquivos do jogo incompletos",
                "Файлы игры неполные", "ゲームファイルが不完全です", "게임 파일이 불완전합니다", "游戏文件不完整", "遊戲檔案不完整");
        put("incomplete",
                "%s is missing:\n%s\n\nThese files belong next to the exefs folder. Choose a folder that holds the complete game.",
                "Il manque dans %s :\n%s\n\nCes fichiers vont à côté du dossier exefs. Choisissez un dossier qui contient le jeu complet.",
                "In %s fehlt:\n%s\n\nDiese Dateien gehören neben den Ordner exefs. Wähle einen Ordner mit dem vollständigen Spiel.",
                "In %s manca:\n%s\n\nQuesti file vanno accanto alla cartella exefs. Scegli una cartella che contenga il gioco completo.",
                "A %s le falta:\n%s\n\nEstos archivos van junto a la carpeta exefs. Elige una carpeta que contenga el juego completo.",
                "Em %s falta:\n%s\n\nEsses arquivos ficam ao lado da pasta exefs. Escolha uma pasta que contenha o jogo completo.",
                "В %s не хватает:\n%s\n\nЭти файлы должны лежать рядом с папкой exefs. Выберите папку с полной игрой.",
                "%s に次のファイルがありません：\n%s\n\nこれらは exefs フォルダーと同じ場所に必要です。ゲーム一式が入ったフォルダーを選んでください。",
                "%s에 다음 파일이 없습니다:\n%s\n\n이 파일들은 exefs 폴더 옆에 있어야 합니다. 게임 전체가 들어 있는 폴더를 선택하세요.",
                "%s 缺少：\n%s\n\n这些文件应与 exefs 文件夹放在一起。请选择包含完整游戏的文件夹。",
                "%s 缺少：\n%s\n\n這些檔案應與 exefs 資料夾放在一起。請選擇包含完整遊戲的資料夾。");
        put("nofiles_t", "No game files there", "Aucun fichier du jeu ici", "Dort sind keine Spieldateien",
                "Nessun file di gioco qui", "No hay archivos del juego ahí", "Não há arquivos do jogo ali",
                "Здесь нет файлов игры", "ゲームファイルがありません", "게임 파일이 없습니다", "此处没有游戏文件", "此處沒有遊戲檔案");
        put("nofiles",
                "%s does not hold the game files. Choose the folder that contains the exefs folder, dvdbnd0.bdt and dvdbnd1.bdt.",
                "%s ne contient pas les fichiers du jeu. Choisissez le dossier qui contient le dossier exefs, dvdbnd0.bdt et dvdbnd1.bdt.",
                "%s enthält keine Spieldateien. Wähle den Ordner mit dem Ordner exefs, dvdbnd0.bdt und dvdbnd1.bdt.",
                "%s non contiene i file di gioco. Scegli la cartella che contiene la cartella exefs, dvdbnd0.bdt e dvdbnd1.bdt.",
                "%s no contiene los archivos del juego. Elige la carpeta que contiene la carpeta exefs, dvdbnd0.bdt y dvdbnd1.bdt.",
                "%s não contém os arquivos do jogo. Escolha a pasta que contém a pasta exefs, dvdbnd0.bdt e dvdbnd1.bdt.",
                "В %s нет файлов игры. Выберите папку, где есть папка exefs, dvdbnd0.bdt и dvdbnd1.bdt.",
                "%s にはゲームファイルがありません。exefs フォルダー、dvdbnd0.bdt、dvdbnd1.bdt が入ったフォルダーを選んでください。",
                "%s에는 게임 파일이 없습니다. exefs 폴더, dvdbnd0.bdt, dvdbnd1.bdt가 있는 폴더를 선택하세요.",
                "%s 中没有游戏文件。请选择包含 exefs 文件夹、dvdbnd0.bdt 和 dvdbnd1.bdt 的文件夹。",
                "%s 中沒有遊戲檔案。請選擇包含 exefs 資料夾、dvdbnd0.bdt 和 dvdbnd1.bdt 的資料夾。");
        put("that_folder", "That folder", "Ce dossier", "Dieser Ordner", "Quella cartella", "Esa carpeta",
                "Essa pasta", "Эта папка", "そのフォルダー", "그 폴더", "该文件夹", "該資料夾");

        // ---- Touch tab
        put("sec_touch", "Touch controls", "Commandes tactiles", "Touch-Steuerung", "Controlli touch",
                "Controles táctiles", "Controles de toque", "Сенсорное управление", "タッチ操作", "터치 조작", "触控操作",
                "觸控操作");
        put("touch_t", "Show touch controls", "Afficher les commandes tactiles", "Touch-Steuerung anzeigen",
                "Mostra controlli touch", "Mostrar controles táctiles", "Mostrar controles de toque",
                "Показывать сенсорное управление", "タッチ操作を表示", "터치 조작 표시", "显示触控操作", "顯示觸控操作");
        put("opacity_t", "Opacity", "Opacité", "Deckkraft", "Opacità", "Opacidad", "Opacidade", "Непрозрачность",
                "不透明度", "불투명도", "不透明度", "不透明度");
        put("cammode_t", "Camera control", "Contrôle de la caméra", "Kamerasteuerung", "Controllo della telecamera",
                "Control de la cámara", "Controle da câmera", "Управление камерой", "カメラ操作", "카메라 조작", "视角控制",
                "視角控制");
        put("cammode_stick", "Stick", "Stick", "Stick", "Stick", "Stick", "Analógico", "Стик", "スティック", "스틱", "摇杆",
                "搖桿");
        put("cammode_swipe", "Swipe", "Glisser", "Wischen", "Scorrimento", "Deslizar", "Deslizar", "Свайп", "スワイプ",
                "스와이프", "滑动", "滑動");
        put("cammode_n",
                "Swipe: drag on the right side of the screen and the camera follows your thumb, faster the faster you move; it stops when your thumb stops. Stick: a floating camera stick appears where you touch.",
                "Glisser : faites glisser le pouce sur la droite de l'écran, la caméra le suit, d'autant plus vite que vous allez vite ; elle s'arrête quand le pouce s'arrête. Stick : un stick caméra apparaît là où vous touchez.",
                "Wischen: Auf der rechten Bildschirmseite ziehen, die Kamera folgt dem Daumen, je schneller, desto schneller; sie hält an, wenn der Daumen anhält. Stick: Ein Kamerastick erscheint dort, wo du tippst.",
                "Scorrimento: trascina sul lato destro dello schermo e la telecamera segue il pollice, più veloce quanto più ti muovi veloce; si ferma quando il pollice si ferma. Stick: uno stick della telecamera appare dove tocchi.",
                "Deslizar: arrastra en el lado derecho de la pantalla y la cámara sigue al pulgar, más rápido cuanto más rápido lo muevas; se detiene cuando el pulgar se detiene. Stick: aparece un stick de cámara donde tocas.",
                "Deslizar: arraste no lado direito da tela e a câmera segue o polegar, mais rápido quanto mais rápido você mover; ela para quando o polegar para. Analógico: um analógico de câmera aparece onde você toca.",
                "Свайп: ведите пальцем по правой части экрана, и камера следует за ним, тем быстрее, чем быстрее движение; она останавливается вместе с пальцем. Стик: стик камеры появляется там, где вы коснулись.",
                "スワイプ：画面の右側をなぞるとカメラが親指に合わせて動き、速く動かすほど速く回ります。親指を止めるとカメラも止まります。スティック：触れた場所にカメラスティックが現れます。",
                "스와이프: 화면 오른쪽을 드래그하면 카메라가 엄지를 따라가며, 빠르게 움직일수록 빠르게 돕니다. 엄지를 멈추면 카메라도 멈춥니다. 스틱: 터치한 곳에 카메라 스틱이 나타납니다.",
                "滑动：在屏幕右侧拖动，视角跟随拇指移动，移动越快转得越快；拇指停下视角也停下。摇杆：在触摸处出现视角摇杆。",
                "滑動：在螢幕右側拖曳，視角跟隨拇指移動，移動越快轉得越快；拇指停下視角也停下。搖桿：在觸碰處出現視角搖桿。");
        put("camspeed_t", "Camera sensitivity", "Sensibilité de la caméra", "Kameraempfindlichkeit",
                "Sensibilità della telecamera", "Sensibilidad de la cámara", "Sensibilidade da câmera",
                "Чувствительность камеры", "カメラ感度", "카메라 감도", "视角灵敏度", "視角靈敏度");
        put("speed_vslow", "Very slow", "Très lente", "Sehr langsam", "Molto lenta", "Muy lenta", "Muito lenta",
                "Очень медленно", "とても遅い", "매우 느리게", "很慢", "很慢");
        put("speed_slow", "Slow", "Lente", "Langsam", "Lenta", "Lenta", "Lenta", "Медленно", "遅い", "느리게", "慢", "慢");
        put("speed_normal", "Normal", "Normale", "Normal", "Normale", "Normal", "Normal", "Обычно", "普通", "보통", "普通",
                "普通");
        put("speed_fast", "Fast", "Rapide", "Schnell", "Veloce", "Rápida", "Rápida", "Быстро", "速い", "빠르게", "快", "快");
        put("speed_faster", "Faster", "Très rapide", "Sehr schnell", "Molto veloce", "Muy rápida", "Muito rápida",
                "Очень быстро", "とても速い", "매우 빠르게", "更快", "更快");
        put("invert_t", "Invert camera", "Inverser la caméra", "Kamera invertieren", "Inverti telecamera",
                "Invertir cámara", "Inverter câmera", "Инвертировать камеру", "カメラを反転", "카메라 반전", "反转视角", "反轉視角");
        put("drift_t", "Prevent right stick centre drift", "Empêcher le recentrage du stick droit",
                "Zurückdriften des rechten Sticks verhindern", "Impedisci il ritorno al centro dello stick destro",
                "Evitar que el stick derecho vuelva al centro", "Impedir que o analógico direito volte ao centro",
                "Не возвращать правый стик в центр", "右スティックの中心への戻りを防ぐ", "오른쪽 스틱 중앙 복귀 방지", "防止右摇杆回中",
                "防止右搖桿回中");
        put("drift_n",
                "On: the camera stick stays where it is while your thumb rests on it, so the camera keeps turning. Off: it drifts back to the centre under a resting thumb and the camera eases to a stop.",
                "Activé : le stick caméra reste en place sous le pouce immobile, la caméra continue de tourner. Désactivé : il revient vers le centre sous le pouce et la caméra ralentit jusqu'à l'arrêt.",
                "An: Der Kamerastick bleibt unter dem ruhenden Daumen stehen, die Kamera dreht weiter. Aus: Er driftet unter dem Daumen zur Mitte zurück und die Kamera kommt sanft zum Stehen.",
                "Sì: lo stick resta dov'è sotto il pollice fermo, quindi la telecamera continua a girare. No: torna verso il centro sotto il pollice e la telecamera si ferma dolcemente.",
                "Sí: el stick de cámara se queda donde está bajo el pulgar quieto, así la cámara sigue girando. No: vuelve al centro bajo el pulgar y la cámara se detiene suavemente.",
                "Ligado: o analógico da câmera fica onde está sob o polegar parado, então a câmera continua girando. Desligado: ele volta ao centro sob o polegar e a câmera para suavemente.",
                "Вкл: стик камеры остаётся на месте под неподвижным пальцем, и камера продолжает поворачиваться. Выкл: он плавно возвращается в центр, и камера останавливается.",
                "オン：親指を止めてもカメラスティックはその位置に留まり、カメラは回り続けます。オフ：止めた親指の下で中心へ戻り、カメラは滑らかに止まります。",
                "켜기: 엄지를 멈춰도 카메라 스틱이 그 자리에 있어 카메라가 계속 회전합니다. 끄기: 멈춘 엄지 아래에서 중앙으로 돌아가 카메라가 부드럽게 멈춥니다.",
                "开：拇指停住时视角摇杆保持原位，视角持续转动。关：拇指停住时摇杆回到中心，视角平滑停止。",
                "開：拇指停住時視角搖桿保持原位，視角持續轉動。關：拇指停住時搖桿回到中心，視角平順停止。");
        put("haptic_t", "Vibrate on touch", "Vibration au toucher", "Vibration bei Berührung", "Vibrazione al tocco",
                "Vibración al tocar", "Vibração ao tocar", "Вибрация при нажатии", "タッチ時に振動", "터치 시 진동", "触摸时振动",
                "觸控時震動");
        put("haptic_n", "A short vibration each time a button is pressed.",
                "Courte vibration à chaque appui sur un bouton.", "Kurze Vibration bei jedem Tastendruck.",
                "Breve vibrazione a ogni pressione di un pulsante.", "Vibración corta cada vez que se pulsa un botón.",
                "Vibração curta sempre que um botão é pressionado.", "Короткая вибрация при каждом нажатии кнопки.",
                "ボタンを押すたびに短く振動します。", "버튼을 누를 때마다 짧게 진동합니다.", "每次按下按键时短暂振动。",
                "每次按下按鍵時短暫震動。");
        put("haptic_s", "Vibration strength", "Intensité de la vibration", "Vibrationsstärke", "Intensità vibrazione",
                "Intensidad de vibración", "Intensidade da vibração", "Сила вибрации", "振動の強さ", "진동 세기", "振动强度",
                "震動強度");
        put("haptic_light", "Light", "Légère", "Leicht", "Leggera", "Suave", "Suave", "Слабая", "弱", "약하게", "轻", "輕");
        put("haptic_mid", "Medium", "Moyenne", "Mittel", "Media", "Media", "Média", "Средняя", "中", "보통", "中", "中");
        put("haptic_strong", "Strong", "Forte", "Stark", "Forte", "Fuerte", "Forte", "Сильная", "強", "강하게", "强", "強");
        put("dyn_t", "Dynamic stick", "Stick dynamique", "Dynamischer Stick", "Stick dinamico", "Stick dinámico",
                "Stick dinâmico", "Динамический стик", "ダイナミックスティック", "다이내믹 스틱", "动态摇杆", "動態搖桿");
        put("dyn_n", "The left stick appears under your finger wherever you touch the left half of the screen, and fades out after 4 seconds untouched.",
                "Le stick gauche apparaît sous votre doigt là où vous touchez la moitié gauche de l'écran.",
                "Der linke Stick erscheint unter dem Finger, wo Sie die linke Bildschirmhälfte berühren.",
                "Lo stick sinistro compare sotto il dito dove tocchi la metà sinistra dello schermo.",
                "El stick izquierdo aparece bajo tu dedo donde toques la mitad izquierda de la pantalla.",
                "O stick esquerdo aparece sob o dedo onde você tocar na metade esquerda da tela.",
                "Левый стик появляется под пальцем в любом месте левой половины экрана.",
                "画面の左半分をタッチした場所に左スティックが現れます。",
                "화면 왼쪽 절반을 터치한 곳에 왼쪽 스틱이 나타납니다.",
                "触摸屏幕左半边的任意位置，左摇杆会出现在手指下。",
                "觸碰螢幕左半邊的任意位置，左搖桿會出現在手指下。");
        put("haptic_m", "Vibration method", "Méthode de vibration", "Vibrationsmethode", "Metodo di vibrazione",
                "Método de vibración", "Método de vibração", "Способ вибрации", "振動の方式", "진동 방식", "振动方式",
                "震動方式");
        put("haptic_both", "Both", "Les deux", "Beide", "Entrambi", "Ambos", "Ambos", "Оба", "両方", "둘 다", "两者",
                "兩者");
        put("haptic_motor", "Motor", "Moteur", "Motor", "Motore", "Motor", "Motor", "Мотор", "モーター", "모터", "马达",
                "馬達");
        put("haptic_sys", "System", "Système", "System", "Sistema", "Sistema", "Sistema", "Система", "システム", "시스템",
                "系统", "系統");
        put("dpad_split", "Split D-pad", "Séparer la croix", "Steuerkreuz trennen", "Separa la croce", "Separar cruceta",
                "Separar direcional", "Разделить крестовину", "十字キーを分離", "방향키 분리", "分开方向键", "分開方向鍵");
        put("dpad_join", "Join D-pad", "Unir la croix", "Steuerkreuz verbinden", "Unisci la croce", "Unir cruceta",
                "Unir direcional", "Объединить крестовину", "十字キーを結合", "방향키 결합", "合并方向键", "合併方向鍵");
        put("dup", "Duplicate", "Dupliquer", "Duplizieren", "Duplica", "Duplicar", "Duplicar", "Дублировать", "複製",
                "복제", "复制", "複製");
        put("dup_del", "Delete copy", "Supprimer la copie", "Kopie löschen", "Elimina copia", "Eliminar copia",
                "Excluir cópia", "Удалить копию", "コピーを削除", "복사본 삭제", "删除副本", "刪除副本");
        put("face_split", "Split A B X Y", "Séparer A B X Y", "A B X Y trennen", "Separa A B X Y", "Separar A B X Y",
                "Separar A B X Y", "Разделить A B X Y", "A B X Y を分離", "A B X Y 분리", "分开 A B X Y", "分開 A B X Y");
        put("face_join", "Join A B X Y", "Unir A B X Y", "A B X Y verbinden", "Unisci A B X Y", "Unir A B X Y",
                "Unir A B X Y", "Объединить A B X Y", "A B X Y を結合", "A B X Y 결합", "合并 A B X Y", "合併 A B X Y");
        put("sec_layout", "Layout", "Disposition", "Anordnung", "Disposizione", "Disposición", "Layout",
                "Расположение", "配置", "배치", "布局", "配置");
        put("layout_n", "Move the buttons and sticks where you like them. The layout is saved.",
                "Placez les boutons et les sticks où vous voulez. La disposition est enregistrée.",
                "Verschiebe Tasten und Sticks dorthin, wo du sie haben willst. Die Anordnung wird gespeichert.",
                "Sposta pulsanti e stick dove preferisci. La disposizione viene salvata.",
                "Mueve los botones y sticks donde prefieras. La disposición se guarda.",
                "Mova os botões e analógicos para onde preferir. O layout é salvo.",
                "Переместите кнопки и стики, куда вам удобно. Расположение сохраняется.",
                "ボタンとスティックを好きな位置に動かせます。配置は保存されます。", "버튼과 스틱을 원하는 위치로 옮길 수 있습니다. 배치는 저장됩니다.",
                "可将按键和摇杆移到你喜欢的位置。布局会被保存。", "可將按鍵和搖桿移到你喜歡的位置。配置會被儲存。");
        put("edit_layout", "Edit layout", "Modifier la disposition", "Anordnung bearbeiten", "Modifica disposizione",
                "Editar disposición", "Editar layout", "Изменить расположение", "配置を編集", "배치 편집", "编辑布局", "編輯配置");
        put("reset_layout", "Reset layout", "Réinitialiser la disposition", "Anordnung zurücksetzen",
                "Ripristina disposizione", "Restablecer disposición", "Redefinir layout", "Сбросить расположение",
                "配置をリセット", "배치 초기화", "重置布局", "重設配置");
        put("layout_reset_done", "Layout reset", "Disposition réinitialisée", "Anordnung zurückgesetzt",
                "Disposizione ripristinata", "Disposición restablecida", "Layout redefinido", "Расположение сброшено",
                "配置をリセットしました", "배치를 초기화했습니다", "布局已重置", "配置已重設");
        put("sec_hud", "HUD", "HUD", "HUD", "HUD", "HUD", "HUD", "HUD", "HUD", "HUD", "HUD", "HUD");
        put("hud_n",
                "Move and resize the game's HUD: life bars, equipped items, souls. The game is held while you edit; it takes effect when you save.",
                "Déplacez et redimensionnez le HUD du jeu : barres de vie, objets équipés, âmes. Le jeu est en pause pendant la modification ; c'est appliqué à l'enregistrement.",
                "Verschiebe und skaliere das HUD des Spiels: Lebensbalken, ausgerüstete Gegenstände, Seelen. Das Spiel ist währenddessen angehalten; es gilt nach dem Speichern.",
                "Sposta e ridimensiona l'HUD del gioco: barre della vita, oggetti equipaggiati, anime. Il gioco resta in pausa durante la modifica; ha effetto dopo il salvataggio.",
                "Mueve y cambia el tamaño del HUD del juego: barras de vida, objetos equipados, almas. El juego queda en pausa mientras editas; se aplica al guardar.",
                "Mova e redimensione o HUD do jogo: barras de vida, itens equipados, almas. O jogo fica em pausa durante a edição; vale ao salvar.",
                "Перемещайте и меняйте размер HUD игры: полосы здоровья, снаряжённые предметы, души. Во время правки игра на паузе; изменения применяются после сохранения.",
                "ゲームの HUD (体力バー、装備アイテム、ソウル) の位置とサイズを変更できます。編集中はゲームが停止し、保存すると反映されます。",
                "게임 HUD(체력 바, 장착 아이템, 소울)의 위치와 크기를 바꿉니다. 편집 중에는 게임이 멈추며, 저장하면 적용됩니다.",
                "移动并调整游戏 HUD（生命条、装备物品、魂）的大小。编辑时游戏会暂停，保存后生效。",
                "移動並調整遊戲 HUD（生命條、裝備物品、魂）的大小。編輯時遊戲會暫停，儲存後生效。");
        put("edit_hud", "Edit HUD", "Modifier le HUD", "HUD bearbeiten", "Modifica HUD", "Editar HUD", "Editar HUD",
                "Изменить HUD", "HUD を編集", "HUD 편집", "编辑 HUD", "編輯 HUD");
        put("reset_hud", "Reset HUD", "Réinitialiser le HUD", "HUD zurücksetzen", "Ripristina HUD", "Restablecer HUD",
                "Redefinir HUD", "Сбросить HUD", "HUD をリセット", "HUD 초기화", "重置 HUD", "重設 HUD");
        put("hud_reset_done", "HUD reset", "HUD réinitialisé", "HUD zurückgesetzt", "HUD ripristinato",
                "HUD restablecido", "HUD redefinido", "HUD сброшен", "HUD をリセットしました", "HUD를 초기화했습니다",
                "HUD 已重置", "HUD 已重設");
        put("hud_help", "Drag a zone to move it \u00b7 pinch or \u2212 / + to resize",
                "Glissez une zone pour la déplacer \u00b7 pincez ou \u2212 / + pour redimensionner",
                "Zone ziehen zum Verschieben \u00b7 Zwei Finger oder \u2212 / + für die Größe",
                "Trascina una zona per spostarla \u00b7 pizzica o \u2212 / + per ridimensionare",
                "Arrastra una zona para moverla \u00b7 pellizca o \u2212 / + para cambiar el tamaño",
                "Arraste uma zona para movê-la \u00b7 pinça ou \u2212 / + para redimensionar",
                "Перетащите зону, чтобы переместить \u00b7 щипок или \u2212 / + для размера",
                "ゾーンをドラッグで移動 \u00b7 ピンチか \u2212 / + でサイズ変更",
                "영역을 끌어서 이동 \u00b7 핀치 또는 \u2212 / + 로 크기 조절",
                "拖动区域以移动 \u00b7 双指缩放或 \u2212 / + 调整大小",
                "拖曳區域以移動 \u00b7 雙指縮放或 \u2212 / + 調整大小");
        put("hud_size_pick", "Tap a zone to resize it", "Touchez une zone pour la redimensionner",
                "Tippe eine Zone an, um ihre Größe zu ändern", "Tocca una zona per ridimensionarla",
                "Toca una zona para cambiar su tamaño", "Toque uma zona para redimensioná-la",
                "Коснитесь зоны, чтобы изменить размер", "サイズを変えるゾーンをタップ", "크기를 바꿀 영역을 누르세요",
                "点击区域以调整大小", "點選區域以調整大小");
        put("hud_zone_tl", "Top left", "Haut gauche", "Oben links", "In alto a sinistra", "Arriba izquierda",
                "Superior esquerdo", "Сверху слева", "左上", "왼쪽 위", "左上", "左上");
        put("hud_zone_tr", "Top right", "Haut droite", "Oben rechts", "In alto a destra", "Arriba derecha",
                "Superior direito", "Сверху справа", "右上", "오른쪽 위", "右上", "右上");
        put("hud_zone_bl", "Bottom left", "Bas gauche", "Unten links", "In basso a sinistra", "Abajo izquierda",
                "Inferior esquerdo", "Снизу слева", "左下", "왼쪽 아래", "左下", "左下");
        put("hud_zone_br", "Bottom right", "Bas droite", "Unten rechts", "In basso a destra", "Abajo derecha",
                "Inferior direito", "Снизу справа", "右下", "오른쪽 아래", "右下", "右下");
        put("hud_zone_bc", "Bottom centre", "Bas centre", "Unten Mitte", "In basso al centro", "Abajo centro",
                "Inferior centro", "Снизу по центру", "下中央", "아래 가운데", "下中", "下中");
        put("edit_help", "Drag to move \u00b7 pinch or \u2212 / + to resize", "Glissez pour déplacer \u00b7 pincez ou \u2212 / + pour redimensionner",
                "Ziehen zum Verschieben \u00b7 Zwei Finger oder \u2212 / + für die Größe", "Trascina per spostare \u00b7 pizzica o \u2212 / + per ridimensionare",
                "Arrastra para mover \u00b7 pellizca o \u2212 / + para cambiar el tamaño", "Arraste para mover \u00b7 pinça ou \u2212 / + para redimensionar",
                "Перетаскивайте для перемещения \u00b7 щипок или \u2212 / + для размера", "ドラッグで移動 \u00b7 ピンチか \u2212 / + でサイズ変更",
                "끌어서 이동 \u00b7 핀치 또는 \u2212 / + 로 크기 조절", "拖动以移动 \u00b7 双指缩放或 \u2212 / + 调整大小",
                "拖曳以移動 \u00b7 雙指縮放或 \u2212 / + 調整大小");
        put("size_pick", "Tap a control to resize it", "Touchez une commande pour la redimensionner",
                "Tippe ein Steuerelement an, um seine Größe zu ändern", "Tocca un controllo per ridimensionarlo",
                "Toca un control para cambiar su tamaño", "Toque um controle para redimensioná-lo",
                "Коснитесь элемента, чтобы изменить размер", "サイズを変える操作ボタンをタップ", "크기를 바꿀 버튼을 누르세요",
                "点击控件以调整大小", "點選控制項以調整大小");
        put("size_of", "Size: %d%%", "Taille : %d %%", "Größe: %d %%", "Dimensione: %d%%", "Tamaño: %d %%", "Tamanho: %d%%",
                "Размер: %d%%", "サイズ：%d%%", "크기: %d%%", "大小：%d%%", "大小：%d%%");
        put("sec_presets", "Layout presets", "Dispositions enregistrées", "Layout-Vorlagen", "Preset di layout",
                "Diseños guardados", "Predefinições de layout", "Пресеты раскладки", "レイアウトプリセット", "레이아웃 프리셋",
                "布局预设", "版面預設");
        put("presets_n", "Save the current layout under a name and switch between saved ones.",
                "Enregistrez la disposition actuelle sous un nom et passez d'une disposition enregistrée à l'autre.",
                "Speichere die aktuelle Anordnung unter einem Namen und wechsle zwischen gespeicherten.",
                "Salva il layout attuale con un nome e passa da uno salvato all'altro.",
                "Guarda el diseño actual con un nombre y cambia entre los guardados.",
                "Salve o layout atual com um nome e alterne entre os salvos.",
                "Сохраните текущую раскладку под именем и переключайтесь между сохранёнными.",
                "現在のレイアウトに名前を付けて保存し、保存したものに切り替えられます。",
                "현재 레이아웃을 이름으로 저장하고 저장된 레이아웃으로 전환할 수 있습니다.",
                "以名称保存当前布局，并在已保存的布局之间切换。", "以名稱儲存目前版面，並在已儲存的版面之間切換。");
        put("preset_save", "Save current layout as preset\u2026", "Enregistrer la disposition actuelle\u2026",
                "Aktuelle Anordnung als Vorlage speichern\u2026", "Salva il layout attuale come preset\u2026",
                "Guardar el diseño actual\u2026", "Salvar o layout atual como predefinição\u2026",
                "Сохранить текущую раскладку\u2026", "現在のレイアウトを保存\u2026", "현재 레이아웃을 프리셋으로 저장\u2026",
                "将当前布局保存为预设\u2026", "將目前版面儲存為預設\u2026");
        put("preset_name", "Preset name", "Nom", "Name der Vorlage", "Nome del preset", "Nombre", "Nome da predefinição",
                "Имя пресета", "プリセット名", "프리셋 이름", "预设名称", "預設名稱");
        put("preset_saved", "Saved \"%s\"", "\u00ab %s \u00bb enregistrée", "\u201e%s\u201c gespeichert", "\"%s\" salvato",
                "\"%s\" guardado", "\"%s\" salvo", "\u00ab%s\u00bb сохранён", "\u300c%s\u300dを保存しました", "\"%s\" 저장됨",
                "已保存\u201c%s\u201d", "已儲存\u300c%s\u300d");
        put("preset_loaded", "Layout \"%s\" in use", "Disposition \u00ab %s \u00bb utilisée", "Anordnung \u201e%s\u201c aktiv",
                "Layout \"%s\" in uso", "Diseño \"%s\" en uso", "Layout \"%s\" em uso", "Раскладка \u00ab%s\u00bb применена",
                "\u300c%s\u300dを使用中", "\"%s\" 레이아웃 사용 중", "正在使用\u201c%s\u201d", "正在使用\u300c%s\u300d");
        put("preset_deleted", "Deleted \"%s\"", "\u00ab %s \u00bb supprimée", "\u201e%s\u201c gelöscht", "\"%s\" eliminato",
                "\"%s\" eliminado", "\"%s\" excluído", "\u00ab%s\u00bb удалён", "\u300c%s\u300dを削除しました", "\"%s\" 삭제됨",
                "已删除\u201c%s\u201d", "已刪除\u300c%s\u300d");
        put("preset_use", "Use", "Utiliser", "Verwenden", "Usa", "Usar", "Usar", "Применить", "使用", "사용", "使用", "使用");
        put("preset_delete", "Delete", "Supprimer", "Löschen", "Elimina", "Eliminar", "Excluir", "Удалить", "削除", "삭제",
                "删除", "刪除");
        put("save", "Save", "Enregistrer", "Speichern", "Salva", "Guardar", "Salvar", "Сохранить", "保存", "저장", "保存",
                "儲存");
        put("reset", "Reset", "Réinitialiser", "Zurücksetzen", "Ripristina", "Restablecer", "Redefinir", "Сбросить",
                "リセット", "초기화", "重置", "重設");
        put("tab_cheats",
                "Cheats",
                "Codes de triche",
                "Cheats",
                "Trucchi",
                "Trucos",
                "Trapaças",
                "Читы",
                "チート",
                "치트",
                "作弊码",
                "作弊碼");
        put("sec_cheats",
                "Cheats",
                "Codes de triche",
                "Cheats",
                "Trucchi",
                "Trucos",
                "Trapaças",
                "Читы",
                "チート",
                "치트",
                "作弊码",
                "作弊碼");
        put("cheats_n",
                "Cheat codes in the Atmosphère format (the same .txt files Eden uses) for this game build, %1$s. They are kept in %2$s. Cheats can crash the game or damage your save: turn on only cheats you trust. Changes apply at once. Long-press a cheat to see its codes or delete it.",
                "Codes de triche au format Atmosphère (les mêmes fichiers .txt qu'Eden) pour cette version du jeu, %1$s. Ils sont enregistrés dans %2$s. Les codes peuvent faire planter le jeu ou abîmer votre sauvegarde : n'activez que ceux en qui vous avez confiance. Les changements s'appliquent immédiatement. Appui long sur un code pour voir son contenu ou le supprimer.",
                "Cheat-Codes im Atmosphère-Format (dieselben .txt-Dateien wie bei Eden) für diesen Spiel-Build, %1$s. Sie liegen in %2$s. Cheats können das Spiel abstürzen lassen oder den Spielstand beschädigen: Schalte nur Cheats ein, denen du vertraust. Änderungen gelten sofort. Lange auf einen Cheat drücken, um seine Codes zu sehen oder ihn zu löschen.",
                "Trucchi nel formato Atmosphère (gli stessi file .txt usati da Eden) per questa build del gioco, %1$s. Sono salvati in %2$s. I trucchi possono bloccare il gioco o danneggiare il salvataggio: attiva solo quelli di cui ti fidi. Le modifiche hanno effetto subito. Tieni premuto un trucco per vederne i codici o eliminarlo.",
                "Trucos en formato Atmosphère (los mismos archivos .txt que usa Eden) para esta versión del juego, %1$s. Se guardan en %2$s. Los trucos pueden cerrar el juego o dañar tu partida guardada: activa solo los que sean de confianza. Los cambios se aplican al instante. Mantén pulsado un truco para ver sus códigos o eliminarlo.",
                "Trapaças no formato Atmosphère (os mesmos arquivos .txt que o Eden usa) para esta versão do jogo, %1$s. Ficam em %2$s. Trapaças podem travar o jogo ou danificar seu save: ative só as que você confia. As mudanças valem na hora. Toque e segure uma trapaça para ver os códigos ou excluí-la.",
                "Чит-коды в формате Atmosphère (те же файлы .txt, что использует Eden) для этой сборки игры, %1$s. Они хранятся в %2$s. Читы могут привести к вылету игры или повредить сохранение: включайте только те, которым доверяете. Изменения применяются сразу. Долгое нажатие на чит — показать коды или удалить его.",
                "このゲームのビルド %1$s 用の Atmosphère 形式のチートコード（Eden と同じ .txt ファイル）です。保存先: %2$s。チートはゲームのクラッシュやセーブデータの破損を招くことがあります。信頼できるものだけをオンにしてください。変更はすぐに反映されます。チートを長押しするとコードの表示や削除ができます。",
                "이 게임 빌드(%1$s)용 Atmosphère 형식 치트 코드입니다(Eden과 같은 .txt 파일). 저장 위치: %2$s. 치트는 게임을 멈추게 하거나 세이브를 손상시킬 수 있으니 믿을 수 있는 것만 켜세요. 변경 사항은 바로 적용됩니다. 치트를 길게 누르면 코드를 보거나 삭제할 수 있습니다.",
                "适用于此游戏版本（%1$s）的 Atmosphère 格式作弊码（与 Eden 使用的 .txt 文件相同）。保存在 %2$s。作弊码可能导致游戏崩溃或损坏存档：只开启你信任的作弊码。更改立即生效。长按作弊码可查看代码或删除。",
                "適用於此遊戲版本（%1$s）的 Atmosphère 格式作弊碼（與 Eden 使用的 .txt 檔案相同）。儲存在 %2$s。作弊碼可能導致遊戲當機或損壞存檔：只開啟你信任的作弊碼。變更立即生效。長按作弊碼可檢視代碼或刪除。");
        put("cheats_none",
                "No cheats for this build yet: import a .txt file or type one below.",
                "Aucun code pour cette version : importez un fichier .txt ou saisissez-en un ci-dessous.",
                "Noch keine Cheats für diesen Build: Importiere eine .txt-Datei oder gib unten einen ein.",
                "Nessun trucco per questa build: importa un file .txt o scrivine uno qui sotto.",
                "Aún no hay trucos para esta versión: importa un archivo .txt o escribe uno abajo.",
                "Ainda não há trapaças para esta versão: importe um arquivo .txt ou digite uma abaixo.",
                "Для этой сборки пока нет читов: импортируйте файл .txt или введите код ниже.",
                "このビルド用のチートはまだありません。.txt ファイルを読み込むか、下で入力してください。",
                "이 빌드용 치트가 아직 없습니다. .txt 파일을 가져오거나 아래에서 입력하세요.",
                "此版本还没有作弊码：导入 .txt 文件或在下方输入。",
                "此版本還沒有作弊碼：匯入 .txt 檔案或在下方輸入。");
        put("cheats_nogame",
                "Cheats can be set up once the game has started.",
                "Les codes se configurent une fois le jeu lancé.",
                "Cheats lassen sich einrichten, sobald das Spiel läuft.",
                "I trucchi si impostano dopo l'avvio del gioco.",
                "Los trucos se configuran una vez iniciado el juego.",
                "As trapaças podem ser configuradas depois que o jogo iniciar.",
                "Читы можно настроить после запуска игры.",
                "チートはゲーム起動後に設定できます。",
                "치트는 게임이 시작된 뒤에 설정할 수 있습니다.",
                "游戏启动后才能设置作弊码。",
                "遊戲啟動後才能設定作弊碼。");
        put("cheat_master",
                "Master code: always on",
                "Code maître : toujours actif",
                "Master-Code: immer aktiv",
                "Codice master: sempre attivo",
                "Código maestro: siempre activo",
                "Código mestre: sempre ativo",
                "Мастер-код: всегда включён",
                "マスターコード: 常にオン",
                "마스터 코드: 항상 켜짐",
                "主代码：始终开启",
                "主代碼：始終開啟");
        put("cheat_bad",
                "Can't be used: %s",
                "Inutilisable : %s",
                "Nicht nutzbar: %s",
                "Non utilizzabile: %s",
                "No se puede usar: %s",
                "Não pode ser usada: %s",
                "Нельзя использовать: %s",
                "使用できません: %s",
                "사용할 수 없음: %s",
                "无法使用：%s",
                "無法使用：%s");
        put("sec_cheats_add",
                "Add cheats",
                "Ajouter des codes",
                "Cheats hinzufügen",
                "Aggiungi trucchi",
                "Añadir trucos",
                "Adicionar trapaças",
                "Добавить читы",
                "チートを追加",
                "치트 추가",
                "添加作弊码",
                "新增作弊碼");
        put("cheat_import",
                "Import a cheat file (.txt)",
                "Importer un fichier de codes (.txt)",
                "Cheat-Datei importieren (.txt)",
                "Importa un file di trucchi (.txt)",
                "Importar archivo de trucos (.txt)",
                "Importar arquivo de trapaças (.txt)",
                "Импортировать файл читов (.txt)",
                "チートファイルを読み込む (.txt)",
                "치트 파일 가져오기 (.txt)",
                "导入作弊码文件 (.txt)",
                "匯入作弊碼檔案 (.txt)");
        put("cheat_type",
                "Type a cheat",
                "Saisir un code",
                "Cheat eingeben",
                "Scrivi un trucco",
                "Escribir un truco",
                "Digitar uma trapaça",
                "Ввести чит",
                "チートを入力",
                "치트 입력",
                "输入作弊码",
                "輸入作弊碼");
        put("cheat_name",
                "Cheat name",
                "Nom du code",
                "Name des Cheats",
                "Nome del trucco",
                "Nombre del truco",
                "Nome da trapaça",
                "Название чита",
                "チート名",
                "치트 이름",
                "作弊码名称",
                "作弊碼名稱");
        put("cheat_codes",
                "Codes, e.g. 04000000 0123ABCD 00000063",
                "Codes, p. ex. 04000000 0123ABCD 00000063",
                "Codes, z. B. 04000000 0123ABCD 00000063",
                "Codici, es. 04000000 0123ABCD 00000063",
                "Códigos, p. ej. 04000000 0123ABCD 00000063",
                "Códigos, ex.: 04000000 0123ABCD 00000063",
                "Коды, напр. 04000000 0123ABCD 00000063",
                "コード 例: 04000000 0123ABCD 00000063",
                "코드 예: 04000000 0123ABCD 00000063",
                "代码，例如 04000000 0123ABCD 00000063",
                "代碼，例如 04000000 0123ABCD 00000063");
        put("cheats_added",
                "Added %d cheat(s).",
                "%d code(s) ajouté(s).",
                "%d Cheat(s) hinzugefügt.",
                "%d trucco/i aggiunto/i.",
                "%d truco(s) añadido(s).",
                "%d trapaça(s) adicionada(s).",
                "Добавлено читов: %d.",
                "%d 件のチートを追加しました。",
                "치트 %d개를 추가했습니다.",
                "已添加 %d 个作弊码。",
                "已新增 %d 個作弊碼。");
        put("cheats_added_bad",
                "Added %1$d cheat(s); %2$d of them can't be used (the list says why).",
                "%1$d code(s) ajouté(s) ; %2$d inutilisable(s) (la liste indique pourquoi).",
                "%1$d Cheat(s) hinzugefügt; %2$d davon nicht nutzbar (die Liste nennt den Grund).",
                "%1$d trucco/i aggiunto/i; %2$d non utilizzabile/i (l'elenco spiega perché).",
                "%1$d truco(s) añadido(s); %2$d no se pueden usar (la lista indica el motivo).",
                "%1$d trapaça(s) adicionada(s); %2$d não podem ser usadas (a lista diz o motivo).",
                "Добавлено читов: %1$d; из них нельзя использовать: %2$d (причина указана в списке).",
                "%1$d 件のチートを追加しました。うち %2$d 件は使用できません（理由は一覧に表示されます）。",
                "치트 %1$d개를 추가했습니다. 그중 %2$d개는 사용할 수 없습니다(이유는 목록에 표시됨).",
                "已添加 %1$d 个作弊码，其中 %2$d 个无法使用（原因见列表）。",
                "已新增 %1$d 個作弊碼，其中 %2$d 個無法使用（原因見清單）。");
        put("cheat_del_failed",
                "The cheat could not be deleted (its file could not be written).",
                "Le code n'a pas pu être supprimé (son fichier n'a pas pu être écrit).",
                "Der Cheat konnte nicht gelöscht werden (seine Datei ließ sich nicht schreiben).",
                "Impossibile eliminare il trucco (non è stato possibile scrivere il suo file).",
                "No se pudo eliminar el truco (no se pudo escribir su archivo).",
                "Não foi possível excluir a trapaça (o arquivo dela não pôde ser gravado).",
                "Не удалось удалить чит (не удалось записать его файл).",
                "チートを削除できませんでした（ファイルに書き込めません）。",
                "치트를 삭제하지 못했습니다(파일을 쓸 수 없음).",
                "无法删除作弊码（无法写入其文件）。",
                "無法刪除作弊碼（無法寫入其檔案）。");
        put("cheat_no_picker",
                "No app is available to choose a file. Copy the .txt file into %s instead (named after the build id), then open this tab again.",
                "Aucune application ne permet de choisir un fichier. Copiez plutôt le fichier .txt dans %s (nommé d'après l'identifiant de version), puis rouvrez cet onglet.",
                "Keine App zum Auswählen einer Datei verfügbar. Kopiere die .txt-Datei stattdessen nach %s (benannt nach der Build-ID) und öffne diesen Tab erneut.",
                "Nessuna app disponibile per scegliere un file. Copia il file .txt in %s (con il nome dell'ID della build), poi riapri questa scheda.",
                "No hay ninguna app para elegir un archivo. Copia el archivo .txt en %s (con el nombre del ID de la versión) y vuelve a abrir esta pestaña.",
                "Nenhum app disponível para escolher um arquivo. Copie o arquivo .txt para %s (com o nome do ID da versão) e abra esta aba de novo.",
                "Нет приложения для выбора файла. Скопируйте файл .txt в %s (с именем по ID сборки) и снова откройте эту вкладку.",
                "ファイルを選べるアプリがありません。代わりに .txt ファイルを %s にコピーし（ファイル名はビルド ID）、このタブを開き直してください。",
                "파일을 고를 앱이 없습니다. 대신 .txt 파일을 %s에 복사한 뒤(이름은 빌드 ID) 이 탭을 다시 여세요.",
                "没有可选择文件的应用。请将 .txt 文件复制到 %s（以版本 ID 命名），然后重新打开此标签页。",
                "沒有可選擇檔案的應用程式。請將 .txt 檔案複製到 %s（以版本 ID 命名），然後重新開啟此分頁。");
        put("sharp_t",
                "Sharp HUD and text",
                "HUD et texte nets",
                "Scharfes HUD und Text",
                "HUD e testo nitidi",
                "HUD y texto nítidos",
                "HUD e texto nítidos",
                "Чёткий интерфейс и текст",
                "くっきりした HUD と文字",
                "선명한 HUD와 글자",
                "清晰的 HUD 和文字",
                "清晰的 HUD 和文字");
        put("sharp_n",
                "Only with a render resolution below 100%: the HUD, menus and text are still drawn at your screen's resolution (up to 1080p) instead of the lower one, so they stay sharp. May reduce performance on weaker GPUs (capped at 720p in Performance mode).",
                "Avec une résolution de rendu inférieure à 100 %, le HUD, les menus et le texte restent dessinés à la résolution de votre écran (jusqu'à 1080p) au lieu de la plus basse : ils restent nets. Peut réduire les performances sur les GPU modestes (limité à 720p en mode Performances).",
                "Bei einer Renderauflösung unter 100 % werden HUD, Menüs und Text weiter in der Auflösung deines Bildschirms (bis 1080p) gezeichnet statt in der niedrigeren, damit sie scharf bleiben. Kann auf schwächeren GPUs die Leistung senken (im Leistungsmodus auf 720p begrenzt).",
                "Con una risoluzione di rendering sotto il 100%, HUD, menu e testo vengono comunque disegnati alla risoluzione dello schermo (fino a 1080p) invece che a quella più bassa, così restano nitidi. Può ridurre le prestazioni sulle GPU meno potenti (limitato a 720p in modalità Prestazioni).",
                "Con una resolución de renderizado inferior al 100 %, el HUD, los menús y el texto se siguen dibujando a la resolución de tu pantalla (hasta 1080p) en lugar de la más baja, para que se vean nítidos. Puede reducir el rendimiento en GPU menos potentes (limitado a 720p en el modo Rendimiento).",
                "Com uma resolução de renderização abaixo de 100%, o HUD, os menus e o texto continuam sendo desenhados na resolução da tela (até 1080p) em vez da mais baixa, para ficarem nítidos. Pode reduzir o desempenho em GPUs mais fracas (limitado a 720p no modo Desempenho).",
                "При разрешении рендеринга ниже 100% интерфейс, меню и текст всё равно рисуются в разрешении экрана (до 1080p), а не в пониженном, и остаются чёткими. Может снизить производительность на слабых GPU (в режиме производительности ограничено 720p).",
                "レンダリング解像度が 100% 未満のとき、HUD・メニュー・文字は低い解像度ではなく画面の解像度 (最大 1080p) で描かれ、くっきり表示されます。性能の低い GPU ではパフォーマンスが下がる場合があります (パフォーマンスモードでは 720p まで)。",
                "렌더링 해상도가 100% 미만일 때 HUD, 메뉴, 글자는 낮은 해상도 대신 화면 해상도(최대 1080p)로 그려져 선명하게 유지됩니다. 성능이 낮은 GPU에서는 성능이 떨어질 수 있습니다(성능 모드에서는 720p로 제한).",
                "渲染分辨率低于 100% 时，HUD、菜单和文字仍以屏幕分辨率（最高 1080p）绘制，而不是较低的分辨率，因此保持清晰。在较弱的 GPU 上可能降低性能（性能模式下限制为 720p）。",
                "渲染解析度低於 100% 時，HUD、選單和文字仍以螢幕解析度（最高 1080p）繪製，而非較低的解析度，因此保持清晰。在較弱的 GPU 上可能降低效能（效能模式下限制為 720p）。");
        put("fxaa_t",
                "Anti-aliasing (FXAA)",
                "Anticrénelage (FXAA)",
                "Kantenglättung (FXAA)",
                "Anti-aliasing (FXAA)",
                "Antialiasing (FXAA)",
                "Anti-aliasing (FXAA)",
                "Сглаживание (FXAA)",
                "アンチエイリアス (FXAA)",
                "안티에일리어싱 (FXAA)",
                "抗锯齿 (FXAA)",
                "反鋸齒 (FXAA)");
        put("fxaa_n",
                "Smooths the jagged edges of the 3D picture before it is enlarged to the screen (FXAA 3.11). Fast is the light one, for Mali GPUs.",
                "Adoucit les contours crénelés de l'image 3D avant son agrandissement à l'écran (FXAA 3.11). Rapide est la version légère, pour les GPU Mali.",
                "Glättet die gezackten Kanten des 3D-Bildes, bevor es auf den Bildschirm vergrößert wird (FXAA 3.11). Schnell ist die leichte Variante, für Mali-GPUs.",
                "Leviga i bordi seghettati dell'immagine 3D prima che venga ingrandita sullo schermo (FXAA 3.11). Veloce è la versione leggera, per GPU Mali.",
                "Suaviza los bordes dentados de la imagen 3D antes de ampliarla a la pantalla (FXAA 3.11). Rápido es la versión ligera, para GPU Mali.",
                "Suaviza as bordas serrilhadas da imagem 3D antes de ser ampliada para a tela (FXAA 3.11). Rápido é a versão leve, para GPUs Mali.",
                "Сглаживает зубчатые края 3D-изображения перед его увеличением до размера экрана (FXAA 3.11). «Быстро» — лёгкий вариант для GPU Mali.",
                "3D 映像を画面に拡大する前に、ギザギザの輪郭を滑らかにします (FXAA 3.11)。高速は Mali GPU 向けの軽量版です。",
                "3D 화면을 화면 크기로 확대하기 전에 계단 현상을 부드럽게 합니다(FXAA 3.11). 빠름은 Mali GPU용 가벼운 방식입니다.",
                "在 3D 画面放大到屏幕之前平滑锯齿边缘（FXAA 3.11）。快速为轻量版，适合 Mali GPU。",
                "在 3D 畫面放大到螢幕之前平滑鋸齒邊緣（FXAA 3.11）。快速為輕量版，適合 Mali GPU。");
        put("fxaa_fast",
                "Fast",
                "Rapide",
                "Schnell",
                "Veloce",
                "Rápido",
                "Rápido",
                "Быстро",
                "高速",
                "빠름",
                "快速",
                "快速");
        put("fxaa_quality",
                "Quality",
                "Qualité",
                "Qualität",
                "Qualità",
                "Calidad",
                "Qualidade",
                "Качество",
                "高品質",
                "품질",
                "画质",
                "畫質");
        put("fsr_t",
                "FSR 1 upscaling",
                "Mise à l'échelle FSR 1",
                "FSR-1-Hochskalierung",
                "Upscaling FSR 1",
                "Escalado FSR 1",
                "Upscaling FSR 1",
                "Масштабирование FSR 1",
                "FSR 1 アップスケーリング",
                "FSR 1 업스케일링",
                "FSR 1 超分辨率",
                "FSR 1 超解析度");
        put("fsr_n",
                "Enlarges the 3D picture to the screen with AMD FSR 1 (edge-adaptive upscaling and sharpening) instead of a plain stretch: sharper at a low render resolution, but costs some GPU time. Also draws the HUD and text sharp.",
                "Agrandit l'image 3D à l'écran avec AMD FSR 1 (mise à l'échelle adaptative aux contours et accentuation) au lieu d'un simple étirement : plus net à basse résolution de rendu, mais coûte du temps GPU. Dessine aussi le HUD et le texte nets.",
                "Vergrößert das 3D-Bild mit AMD FSR 1 (kantenadaptive Hochskalierung und Schärfung) statt einfacher Streckung auf den Bildschirm: schärfer bei niedriger Renderauflösung, kostet aber etwas GPU-Zeit. Zeichnet auch HUD und Text scharf.",
                "Ingrandisce l'immagine 3D sullo schermo con AMD FSR 1 (upscaling adattivo ai bordi e nitidezza) invece di un semplice allungamento: più nitida a bassa risoluzione di rendering, ma costa tempo GPU. Disegna anche HUD e testo nitidi.",
                "Amplía la imagen 3D a la pantalla con AMD FSR 1 (escalado adaptativo a los bordes y nitidez) en lugar de un simple estiramiento: más nítida a baja resolución de renderizado, pero cuesta tiempo de GPU. También dibuja el HUD y el texto nítidos.",
                "Amplia a imagem 3D para a tela com AMD FSR 1 (upscaling adaptativo às bordas e nitidez) em vez de um simples esticamento: mais nítida em baixa resolução de renderização, mas custa tempo de GPU. Também desenha o HUD e o texto nítidos.",
                "Увеличивает 3D-изображение до размера экрана с помощью AMD FSR 1 (масштабирование с учётом краёв и повышение резкости) вместо простого растяжения: чётче при низком разрешении рендеринга, но нагружает GPU. Также делает интерфейс и текст чёткими.",
                "3D 映像を単純な引き伸ばしではなく AMD FSR 1 (輪郭適応アップスケーリングとシャープ化) で画面に拡大します。低いレンダリング解像度でもくっきりしますが、GPU 負荷が増えます。HUD と文字もくっきり描画されます。",
                "3D 화면을 단순히 늘리는 대신 AMD FSR 1(윤곽 적응형 업스케일링과 샤프닝)로 화면에 확대합니다. 낮은 렌더링 해상도에서 더 선명하지만 GPU 시간이 듭니다. HUD와 글자도 선명하게 그려집니다.",
                "使用 AMD FSR 1（边缘自适应放大与锐化）而非简单拉伸将 3D 画面放大到屏幕：在低渲染分辨率下更清晰，但会消耗一些 GPU 性能。同时让 HUD 和文字保持清晰。",
                "使用 AMD FSR 1（邊緣自適應放大與銳化）而非簡單拉伸將 3D 畫面放大到螢幕：在低渲染解析度下更清晰，但會消耗一些 GPU 效能。同時讓 HUD 和文字保持清晰。");
        put("shq_t",
                "Shadow quality",
                "Qualité des ombres",
                "Schattenqualität",
                "Qualità ombre",
                "Calidad de sombras",
                "Qualidade das sombras",
                "Качество теней",
                "影の品質",
                "그림자 품질",
                "阴影质量",
                "陰影品質");
        put("shq_n",
                "Off skips the shadow pass completely: the biggest saving on weak GPUs, but nothing casts shadows. Low and Medium draw smaller shadow maps.",
                "Désactivé saute entièrement la passe des ombres : le plus gros gain sur les GPU faibles, mais plus rien ne projette d'ombre. Basse et Moyenne dessinent des cartes d'ombres plus petites.",
                "Aus lässt den Schattendurchgang ganz weg: die größte Ersparnis auf schwachen GPUs, aber nichts wirft mehr Schatten. Niedrig und Mittel zeichnen kleinere Schattenkarten.",
                "Disattivato salta del tutto il passaggio delle ombre: il risparmio maggiore sulle GPU deboli, ma niente proietta più ombre. Bassa e Media disegnano mappe d'ombra più piccole.",
                "Desactivado omite por completo la pasada de sombras: el mayor ahorro en GPU débiles, pero nada proyecta sombras. Baja y Media dibujan mapas de sombras más pequeños.",
                "Desligado pula totalmente a passagem de sombras: a maior economia em GPUs fracas, mas nada projeta sombras. Baixa e Média desenham mapas de sombra menores.",
                "«Выкл» полностью пропускает проход теней: наибольшая экономия на слабых GPU, но ничто не отбрасывает тень. «Низкое» и «Среднее» рисуют карты теней меньшего размера.",
                "オフは影の描画パスを完全に省きます。性能の低い GPU で最も効果が大きい反面、影が一切出なくなります。低・中はより小さいシャドウマップを描きます。",
                "끄기는 그림자 패스를 완전히 건너뜁니다. 약한 GPU에서 가장 큰 절약이지만 그림자가 전혀 생기지 않습니다. 낮음과 중간은 더 작은 그림자 맵을 그립니다.",
                "关闭会完全跳过阴影渲染：在性能较弱的 GPU 上节省最多，但不会再有任何阴影。低和中会绘制较小的阴影贴图。",
                "關閉會完全跳過陰影渲染：在效能較弱的 GPU 上節省最多，但不會再有任何陰影。低和中會繪製較小的陰影貼圖。");
        put("shq_off",
                "Off",
                "Désactivé",
                "Aus",
                "Disattivato",
                "Desactivado",
                "Desligado",
                "Выкл",
                "オフ",
                "끄기",
                "关",
                "關");
        put("shq_low",
                "Low (512)",
                "Basse (512)",
                "Niedrig (512)",
                "Bassa (512)",
                "Baja (512)",
                "Baixa (512)",
                "Низкое (512)",
                "低 (512)",
                "낮음 (512)",
                "低 (512)",
                "低 (512)");
        put("shq_med",
                "Medium (1024)",
                "Moyenne (1024)",
                "Mittel (1024)",
                "Media (1024)",
                "Media (1024)",
                "Média (1024)",
                "Среднее (1024)",
                "中 (1024)",
                "중간 (1024)",
                "中 (1024)",
                "中 (1024)");
        put("shq_high",
                "High (game default)",
                "Haute (par défaut du jeu)",
                "Hoch (Spielstandard)",
                "Alta (predefinita del gioco)",
                "Alta (predeterminada del juego)",
                "Alta (padrão do jogo)",
                "Высокое (как в игре)",
                "高 (ゲーム標準)",
                "높음 (게임 기본값)",
                "高（游戏默认）",
                "高（遊戲預設）");
        put("prepass_all", "All", "Tout", "Alle", "Tutti", "Todos", "Todos", "Все", "すべて", "전체", "全部", "全部");
        put("prepass_alpha", "Alpha-tested only", "Alpha-test seulement", "Nur Alpha-Test", "Solo alpha test",
                "Solo con alpha test", "Só com alpha test", "Только с альфа-тестом", "アルファテストのみ", "알파 테스트만",
                "仅 Alpha 测试", "僅 Alpha 測試");
        put("prepass_alpha_n",
                "Alpha-tested only skips just the foliage, fences and other cut-out objects there (the costly part) and keeps the rest.",
                "Alpha-test seulement ne retire que le feuillage, les grilles et autres objets découpés (la partie coûteuse) et garde le reste.",
                "Nur Alpha-Test lässt dort nur Laub, Zäune und andere ausgeschnittene Objekte weg (der teure Teil) und behält den Rest.",
                "Solo alpha test salta solo fogliame, recinzioni e altri oggetti ritagliati (la parte costosa) e mantiene il resto.",
                "Solo con alpha test omite solo el follaje, las vallas y otros objetos recortados (la parte costosa) y mantiene el resto.",
                "Só com alpha test pula apenas folhagem, cercas e outros objetos recortados (a parte cara) e mantém o resto.",
                "«Только с альфа-тестом» пропускает лишь листву, решётки и другие вырезанные объекты (самую затратную часть), остальное сохраняется.",
                "「アルファテストのみ」は葉や柵などの切り抜きオブジェクト (負荷の大きい部分) だけを省き、残りは維持します。",
                "'알파 테스트만'은 나뭇잎, 울타리 등 잘라낸 오브젝트(비용이 큰 부분)만 건너뛰고 나머지는 유지합니다.",
                "“仅 Alpha 测试”只跳过树叶、栅栏等镂空物体（开销大的部分），其余保留。",
                "「僅 Alpha 測試」只略過樹葉、柵欄等鏤空物件（開銷大的部分），其餘保留。");
        put("prepass_t",
                "Skip depth prepass",
                "Sauter la pré-passe de profondeur",
                "Tiefen-Vorpass überspringen",
                "Salta il pre-pass di profondità",
                "Omitir prepasada de profundidad",
                "Pular pré-passagem de profundidade",
                "Пропуск прохода глубины",
                "深度プリパスを省略",
                "깊이 프리패스 건너뛰기",
                "跳过深度预渲染",
                "跳過深度預渲染");
        put("prepass_n",
                "The game draws its world twice: once for depth only, then in colour. Tile-based GPUs like Mali do not need the first pass, so it is left out and the colour pass writes the depth: about half the vertex work. Turn off if objects show through walls or flicker.",
                "Le jeu dessine son monde deux fois : d'abord la profondeur seule, puis en couleur. Les GPU à tuiles comme Mali n'ont pas besoin de la première passe : elle est sautée et la passe couleur écrit la profondeur, soit environ la moitié du travail sur les sommets. Désactivez si des objets apparaissent à travers les murs ou scintillent.",
                "Das Spiel zeichnet seine Welt zweimal: erst nur die Tiefe, dann in Farbe. Kachelbasierte GPUs wie Mali brauchen den ersten Durchgang nicht, er wird ausgelassen und der Farbdurchgang schreibt die Tiefe: etwa halb so viel Vertex-Arbeit. Ausschalten, wenn Objekte durch Wände scheinen oder flackern.",
                "Il gioco disegna il mondo due volte: prima solo la profondità, poi a colori. Le GPU a tile come Mali non hanno bisogno del primo passaggio, quindi viene saltato e il passaggio a colori scrive la profondità: circa metà del lavoro sui vertici. Disattiva se gli oggetti si vedono attraverso i muri o sfarfallano.",
                "El juego dibuja su mundo dos veces: primero solo la profundidad y luego en color. Las GPU por mosaicos como Mali no necesitan la primera pasada, así que se omite y la pasada de color escribe la profundidad: cerca de la mitad del trabajo de vértices. Desactívalo si se ven objetos a través de las paredes o parpadean.",
                "O jogo desenha o mundo duas vezes: primeiro só a profundidade, depois em cores. GPUs baseadas em tiles como Mali não precisam da primeira passagem, então ela é pulada e a passagem de cor escreve a profundidade: cerca de metade do trabalho de vértices. Desligue se objetos aparecerem através das paredes ou piscarem.",
                "Игра рисует мир дважды: сначала только глубину, затем в цвете. Тайловым GPU вроде Mali первый проход не нужен, поэтому он пропускается, а глубину пишет цветовой проход: примерно вдвое меньше работы с вершинами. Выключите, если объекты видны сквозь стены или мерцают.",
                "ゲームはワールドを 2 回描画します (深度のみ、次にカラー)。Mali のようなタイル型 GPU では最初のパスは不要なため省き、カラーパスで深度を書き込みます。頂点処理がおよそ半分になります。物体が壁越しに見えたりちらついたりする場合はオフにしてください。",
                "게임은 월드를 두 번 그립니다(깊이만, 그다음 컬러). Mali 같은 타일 기반 GPU에는 첫 번째 패스가 필요 없으므로 생략하고 컬러 패스가 깊이를 기록합니다. 정점 작업이 약 절반으로 줄어듭니다. 물체가 벽을 통해 보이거나 깜박이면 끄세요.",
                "游戏会将世界绘制两次：先只绘制深度，再绘制颜色。Mali 等基于图块的 GPU 不需要第一遍，因此跳过它并由颜色渲染写入深度：顶点工作量约减半。如果物体透过墙壁显示或闪烁，请关闭。",
                "遊戲會將世界繪製兩次：先只繪製深度，再繪製顏色。Mali 等基於圖塊的 GPU 不需要第一遍，因此跳過它並由顏色渲染寫入深度：頂點工作量約減半。若物體透過牆壁顯示或閃爍，請關閉。");
        put("hidden_t",
                "Skip hidden objects",
                "Ignorer les objets cachés",
                "Verdeckte Objekte auslassen",
                "Salta gli oggetti nascosti",
                "Omitir objetos ocultos",
                "Pular objetos ocultos",
                "Пропуск скрытых объектов",
                "隠れた物体を省略",
                "가려진 물체 건너뛰기",
                "跳过隐藏物体",
                "跳過隱藏物體");
        put("hidden_n",
                "Does not draw objects that covered no pixel in the last frames (retested every few frames). Faster on weak GPUs. Gentle draws everything while the camera moves, so turning shows no pop-in; Aggressive saves more but objects coming into view can appear a few frames late.",
                "Ne dessine pas les objets qui n'ont couvert aucun pixel ces dernières images (revérifiés toutes les quelques images). Plus rapide sur les GPU faibles. Doux dessine tout pendant que la caméra bouge, donc aucun objet n'apparaît en retard en tournant ; Agressif économise plus mais un objet qui entre dans le champ peut apparaître avec quelques images de retard.",
                "Zeichnet keine Objekte, die in den letzten Bildern kein Pixel bedeckt haben (alle paar Bilder erneut geprüft). Schneller auf schwachen GPUs. Sanft zeichnet alles, solange sich die Kamera bewegt, also kein Aufploppen beim Drehen; Aggressiv spart mehr, aber Objekte, die ins Bild kommen, können ein paar Bilder zu spät erscheinen.",
                "Non disegna gli oggetti che non hanno coperto alcun pixel negli ultimi fotogrammi (ricontrollati ogni pochi fotogrammi). Più veloce sulle GPU deboli. Delicato disegna tutto mentre la telecamera si muove, quindi niente pop-in girandosi; Aggressivo risparmia di più ma gli oggetti che entrano in vista possono comparire con qualche fotogramma di ritardo.",
                "No dibuja los objetos que no cubrieron ningún píxel en los últimos fotogramas (se comprueban de nuevo cada pocos fotogramas). Más rápido en GPU débiles. Suave dibuja todo mientras la cámara se mueve, así que al girar no aparecen objetos tarde; Agresivo ahorra más, pero los objetos que entran en vista pueden aparecer unos fotogramas tarde.",
                "Não desenha objetos que não cobriram nenhum pixel nos últimos quadros (verificados de novo a cada poucos quadros). Mais rápido em GPUs fracas. Suave desenha tudo enquanto a câmera se move, então girar não causa pop-in; Agressivo economiza mais, mas objetos que entram em vista podem aparecer alguns quadros atrasados.",
                "Не рисует объекты, которые не заняли ни одного пикселя в последних кадрах (проверяются снова каждые несколько кадров). Быстрее на слабых GPU. «Мягко» рисует всё, пока камера движется, поэтому при повороте ничего не появляется с опозданием; «Агрессивно» экономит больше, но объекты, попадающие в поле зрения, могут появиться на несколько кадров позже.",
                "直近のフレームで 1 ピクセルも描かれなかった物体を描画しません (数フレームごとに再確認)。性能の低い GPU で速くなります。「控えめ」はカメラが動いている間はすべて描画するため、振り向いても遅れて現れる物体はありません。「積極的」はより節約しますが、視界に入った物体が数フレーム遅れて表示されることがあります。",
                "최근 프레임에서 픽셀을 하나도 차지하지 않은 물체를 그리지 않습니다(몇 프레임마다 다시 확인). 약한 GPU에서 더 빠릅니다. 부드럽게는 카메라가 움직이는 동안 모두 그리므로 회전할 때 물체가 늦게 나타나지 않습니다. 적극적은 더 많이 절약하지만 시야에 들어온 물체가 몇 프레임 늦게 나타날 수 있습니다.",
                "不绘制最近几帧中没有覆盖任何像素的物体（每隔几帧重新检测）。在性能较弱的 GPU 上更快。温和模式在镜头移动时绘制所有物体，因此转动镜头不会出现物体延迟出现；激进模式节省更多，但进入视野的物体可能会晚几帧出现。",
                "不繪製最近幾幀中沒有覆蓋任何像素的物體（每隔幾幀重新檢測）。在效能較弱的 GPU 上更快。溫和模式在鏡頭移動時繪製所有物體，因此轉動鏡頭不會出現物體延遲出現；激進模式節省更多，但進入視野的物體可能會晚幾幀出現。");
        put("hidden_gentle",
                "Gentle",
                "Doux",
                "Sanft",
                "Delicato",
                "Suave",
                "Suave",
                "Мягко",
                "控えめ",
                "부드럽게",
                "温和",
                "溫和");
        put("hidden_aggr",
                "Aggressive",
                "Agressif",
                "Aggressiv",
                "Aggressivo",
                "Agresivo",
                "Agressivo",
                "Агрессивно",
                "積極的",
                "적극적",
                "激进",
                "激進");
        put("aniso_t",
                "Anisotropic filtering",
                "Filtrage anisotrope",
                "Anisotrope Filterung",
                "Filtro anisotropico",
                "Filtrado anisotrópico",
                "Filtragem anisotrópica",
                "Анизотропная фильтрация",
                "異方性フィルタリング",
                "비등방성 필터링",
                "各向异性过滤",
                "非等向性過濾");
        put("aniso_n",
                "Keeps floors, walls and roads sharp when seen at a low angle. Higher levels cost a little GPU time (more on Mali). Game default uses what the game asks for.",
                "Garde nets les sols, murs et routes vus sous un angle rasant. Les niveaux élevés coûtent un peu de temps GPU (plus sur Mali). Par défaut du jeu utilise ce que le jeu demande.",
                "Hält Böden, Wände und Wege aus flachem Blickwinkel scharf. Höhere Stufen kosten etwas GPU-Zeit (mehr auf Mali). Spielstandard nimmt, was das Spiel verlangt.",
                "Mantiene nitidi pavimenti, muri e strade visti da un angolo radente. I livelli più alti costano un po' di tempo GPU (di più su Mali). Predefinito del gioco usa ciò che chiede il gioco.",
                "Mantiene nítidos los suelos, muros y caminos vistos desde un ángulo bajo. Los niveles altos cuestan algo de tiempo de GPU (más en Mali). Predeterminado del juego usa lo que pide el juego.",
                "Mantém nítidos pisos, paredes e caminhos vistos de ângulo baixo. Níveis mais altos custam um pouco de tempo de GPU (mais em Mali). Padrão do jogo usa o que o jogo pede.",
                "Сохраняет чёткость полов, стен и дорог под острым углом обзора. Высокие уровни немного нагружают GPU (сильнее на Mali). «Как в игре» использует то, что запрашивает игра.",
                "床・壁・道を浅い角度から見てもくっきり保ちます。高いレベルほど GPU 負荷が少し増えます (Mali ではより大きく)。「ゲーム標準」はゲームの指定どおりです。",
                "낮은 각도에서 본 바닥, 벽, 길을 선명하게 유지합니다. 높은 단계일수록 GPU 시간이 조금 더 듭니다(Mali에서는 더 많이). 게임 기본값은 게임이 요청하는 값을 씁니다.",
                "以较低角度观看时让地面、墙壁和道路保持清晰。等级越高 GPU 负担略大（Mali 上更明显）。游戏默认使用游戏自身的设定。",
                "以較低角度觀看時讓地面、牆壁和道路保持清晰。等級越高 GPU 負擔略大（Mali 上更明顯）。遊戲預設使用遊戲本身的設定。");
        put("aniso_game",
                "Game default",
                "Par défaut du jeu",
                "Spielstandard",
                "Predefinito del gioco",
                "Predeterminado del juego",
                "Padrão do jogo",
                "Как в игре",
                "ゲーム標準",
                "게임 기본값",
                "游戏默认",
                "遊戲預設");
        put("texc_t",
                "Texture disk cache",
                "Cache disque des textures",
                "Textur-Cache auf dem Speicher",
                "Cache texture su disco",
                "Caché de texturas en disco",
                "Cache de texturas em disco",
                "Дисковый кэш текстур",
                "テクスチャのディスクキャッシュ",
                "텍스처 디스크 캐시",
                "纹理磁盘缓存",
                "紋理磁碟快取");
        put("texc_n",
                "Saves textures converted to ETC2 or ASTC in DSRNative/cache, so later visits to an area skip the conversion (shorter freezes when loading). Only used on GPUs without BC textures.",
                "Enregistre les textures converties en ETC2 ou ASTC dans DSRNative/cache : les visites suivantes d'une zone sautent la conversion (gels plus courts au chargement). Utilisé seulement sur les GPU sans textures BC.",
                "Speichert nach ETC2 oder ASTC umgewandelte Texturen in DSRNative/cache, damit spätere Besuche eines Gebiets die Umwandlung überspringen (kürzere Hänger beim Laden). Nur auf GPUs ohne BC-Texturen.",
                "Salva le texture convertite in ETC2 o ASTC in DSRNative/cache, così le visite successive a un'area saltano la conversione (blocchi più brevi al caricamento). Usato solo sulle GPU senza texture BC.",
                "Guarda las texturas convertidas a ETC2 o ASTC en DSRNative/cache, para que las siguientes visitas a una zona se salten la conversión (congelones más cortos al cargar). Solo se usa en GPU sin texturas BC.",
                "Salva as texturas convertidas para ETC2 ou ASTC em DSRNative/cache, para que as próximas visitas a uma área pulem a conversão (travadas mais curtas ao carregar). Só é usado em GPUs sem texturas BC.",
                "Сохраняет текстуры, преобразованные в ETC2 или ASTC, в DSRNative/cache, чтобы при следующих посещениях локации преобразование пропускалось (короче зависания при загрузке). Только для GPU без BC-текстур.",
                "ETC2 や ASTC に変換したテクスチャを DSRNative/cache に保存し、同じエリアを次に訪れたときは変換を省きます (読み込み時の停止が短くなります)。BC テクスチャ非対応の GPU でのみ使われます。",
                "ETC2나 ASTC로 변환한 텍스처를 DSRNative/cache에 저장해, 같은 지역을 다시 방문할 때 변환을 건너뜁니다(로딩 시 멈춤이 짧아짐). BC 텍스처를 지원하지 않는 GPU에서만 사용됩니다.",
                "将转换为 ETC2 或 ASTC 的纹理保存到 DSRNative/cache，之后再次进入同一区域时跳过转换（加载时卡顿更短）。仅在不支持 BC 纹理的 GPU 上使用。",
                "將轉換為 ETC2 或 ASTC 的紋理儲存到 DSRNative/cache，之後再次進入同一區域時略過轉換（載入時卡頓更短）。僅在不支援 BC 紋理的 GPU 上使用。");
        put("geo_t",
                "Geometry cache",
                "Cache de géométrie",
                "Geometrie-Cache",
                "Cache della geometria",
                "Caché de geometría",
                "Cache de geometria",
                "Кэш геометрии",
                "ジオメトリキャッシュ",
                "지오메트리 캐시",
                "几何缓存",
                "幾何快取");
        put("geo_n",
                "Memory for the level's vertex data kept on the GPU. Smaller uses less RAM (for phones with 4 GB), but it fills up sooner and is emptied and refilled with a short stutter each time. Performance mode sets 96 MB.",
                "Mémoire pour les données de sommets du niveau gardées sur le GPU. Plus petit = moins de RAM (pour les téléphones de 4 Go), mais le cache se remplit plus vite et est vidé puis rechargé, avec une courte saccade à chaque fois. Le mode performance met 96 Mo.",
                "Speicher für die Vertexdaten des Levels, die auf der GPU bleiben. Kleiner braucht weniger RAM (für Handys mit 4 GB), füllt sich aber schneller und wird dann geleert und neu gefüllt, jedes Mal mit einem kurzen Ruckler. Der Leistungsmodus stellt 96 MB ein.",
                "Memoria per i dati dei vertici del livello tenuti sulla GPU. Più piccola usa meno RAM (per telefoni da 4 GB), ma si riempie prima e viene svuotata e ricaricata con un breve scatto ogni volta. La modalità prestazioni imposta 96 MB.",
                "Memoria para los datos de vértices del nivel guardados en la GPU. Más pequeña usa menos RAM (para teléfonos de 4 GB), pero se llena antes y se vacía y recarga con un breve tirón cada vez. El modo rendimiento pone 96 MB.",
                "Memória para os dados de vértices do nível mantidos na GPU. Menor usa menos RAM (para celulares de 4 GB), mas enche mais rápido e é esvaziada e recarregada com um breve travamento a cada vez. O modo desempenho define 96 MB.",
                "Память для данных вершин уровня, хранящихся на GPU. Меньший размер — меньше ОЗУ (для телефонов с 4 ГБ), но кэш быстрее заполняется и очищается с повторной загрузкой, каждый раз с короткой заминкой. Режим производительности ставит 96 МБ.",
                "GPU 上に保持するステージの頂点データ用メモリ。小さいほど RAM の使用量が減ります (4 GB の端末向け) が、早くいっぱいになり、そのたびに空にして読み直すため短いカクつきが起きます。パフォーマンスモードは 96 MB にします。",
                "GPU에 보관하는 레벨 정점 데이터용 메모리입니다. 작을수록 RAM을 덜 쓰지만(4 GB 휴대폰용), 더 빨리 가득 차서 비우고 다시 채울 때마다 짧은 끊김이 생깁니다. 성능 모드는 96 MB로 설정합니다.",
                "保存在 GPU 上的关卡顶点数据所用内存。越小占用 RAM 越少（适合 4 GB 手机），但会更快填满，每次清空并重新填充时都会短暂卡顿。性能模式会设为 96 MB。",
                "保存在 GPU 上的關卡頂點資料所用記憶體。越小佔用 RAM 越少（適合 4 GB 手機），但會更快填滿，每次清空並重新填充時都會短暫卡頓。效能模式會設為 96 MB。");
        put("post_t",
                "Lighter post-processing",
                "Post-traitement allégé",
                "Leichtere Nachbearbeitung",
                "Post-elaborazione leggera",
                "Posprocesado ligero",
                "Pós-processamento leve",
                "Облегчённая постобработка",
                "軽量ポストプロセス",
                "가벼운 후처리",
                "轻量后期处理",
                "輕量後期處理");
        put("post_n",
                "Turns off ambient occlusion, depth of field, camera motion blur, light shafts and bloom: much less work for weaker GPUs, a slightly flatter picture. Performance mode turns it on for GPUs without BC support.",
                "Désactive l'occlusion ambiante, la profondeur de champ, le flou de mouvement de la caméra, les rayons de lumière et le bloom : bien moins de travail pour les GPU modestes, une image un peu plus plate. Le mode performance l'active pour les GPU sans prise en charge BC.",
                "Schaltet Umgebungsverdeckung, Tiefenschärfe, Kamera-Bewegungsunschärfe, Lichtstrahlen und Bloom ab: viel weniger Arbeit für schwächere GPUs, ein etwas flacheres Bild. Der Leistungsmodus schaltet es bei GPUs ohne BC-Unterstützung ein.",
                "Disattiva occlusione ambientale, profondità di campo, sfocatura di movimento della telecamera, raggi di luce e bloom: molto meno lavoro per le GPU più deboli, un'immagine un po' più piatta. La modalità prestazioni lo attiva sulle GPU senza supporto BC.",
                "Desactiva la oclusión ambiental, la profundidad de campo, el desenfoque de movimiento de cámara, los rayos de luz y el bloom: mucho menos trabajo para GPU modestas, una imagen algo más plana. El modo rendimiento lo activa en GPU sin soporte BC.",
                "Desliga a oclusão de ambiente, a profundidade de campo, o desfoque de movimento da câmera, os raios de luz e o bloom: bem menos trabalho para GPUs mais fracas, uma imagem um pouco mais plana. O modo desempenho liga isso em GPUs sem suporte a BC.",
                "Отключает фоновое затенение, глубину резкости, размытие при движении камеры, лучи света и свечение (bloom): намного меньше работы для слабых GPU, картинка чуть более плоская. Режим производительности включает это на GPU без поддержки BC.",
                "アンビエントオクルージョン、被写界深度、カメラのモーションブラー、光芒、ブルームをオフにします。性能の低い GPU の負荷が大きく下がり、画面はやや平坦になります。パフォーマンスモードは BC 非対応の GPU でこれをオンにします。",
                "앰비언트 오클루전, 피사계 심도, 카메라 모션 블러, 빛줄기, 블룸을 끕니다. 약한 GPU의 작업이 크게 줄고 화면은 약간 평평해집니다. 성능 모드는 BC를 지원하지 않는 GPU에서 이 옵션을 켭니다.",
                "关闭环境光遮蔽、景深、镜头动态模糊、光束和泛光：大幅减轻较弱 GPU 的负担，画面略显平淡。性能模式会在不支持 BC 的 GPU 上开启此项。",
                "關閉環境光遮蔽、景深、鏡頭動態模糊、光束和泛光：大幅減輕較弱 GPU 的負擔，畫面略顯平淡。效能模式會在不支援 BC 的 GPU 上開啟此項。");
        put("perm_t",
                "Storage access needed",
                "Accès au stockage requis",
                "Speicherzugriff erforderlich",
                "Accesso alla memoria necessario",
                "Se necesita acceso al almacenamiento",
                "Acesso ao armazenamento necessário",
                "Нужен доступ к хранилищу",
                "ストレージへのアクセスが必要です",
                "저장공간 접근 권한 필요",
                "需要存储访问权限",
                "需要儲存空間存取權");
        put("perm_n",
                "DSR Native keeps the game files, your saves and its settings in Download/DSRNative. Turn on \"All files access\" for DSR Native on the next screen, then come back.",
                "DSR Native garde les fichiers du jeu, vos sauvegardes et ses réglages dans Download/DSRNative. Activez « Accès à tous les fichiers » pour DSR Native sur l'écran suivant, puis revenez.",
                "DSR Native speichert die Spieldateien, deine Spielstände und seine Einstellungen in Download/DSRNative. Aktiviere auf dem nächsten Bildschirm „Zugriff auf alle Dateien“ für DSR Native und kehre dann zurück.",
                "DSR Native tiene i file del gioco, i tuoi salvataggi e le sue impostazioni in Download/DSRNative. Attiva \"Accesso a tutti i file\" per DSR Native nella schermata successiva, poi torna qui.",
                "DSR Native guarda los archivos del juego, tus partidas y sus ajustes en Download/DSRNative. Activa «Acceso a todos los archivos» para DSR Native en la siguiente pantalla y vuelve.",
                "O DSR Native guarda os arquivos do jogo, seus saves e as configurações em Download/DSRNative. Ative \"Acesso a todos os arquivos\" para o DSR Native na próxima tela e depois volte.",
                "DSR Native хранит файлы игры, ваши сохранения и настройки в Download/DSRNative. Включите «Доступ ко всем файлам» для DSR Native на следующем экране и вернитесь.",
                "DSR Native はゲームファイル、セーブデータ、設定を Download/DSRNative に保存します。次の画面で DSR Native の「すべてのファイルへのアクセス」をオンにしてから戻ってください。",
                "DSR Native는 게임 파일, 세이브, 설정을 Download/DSRNative에 보관합니다. 다음 화면에서 DSR Native의 '모든 파일 액세스'를 켠 뒤 돌아오세요.",
                "DSR Native 将游戏文件、存档和设置保存在 Download/DSRNative。请在下一个界面为 DSR Native 开启“所有文件访问权限”，然后返回。",
                "DSR Native 將遊戲檔案、存檔和設定保存在 Download/DSRNative。請在下一個畫面為 DSR Native 開啟「所有檔案存取權」，然後返回。");
        put("perm_open",
                "Open settings",
                "Ouvrir les réglages",
                "Einstellungen öffnen",
                "Apri impostazioni",
                "Abrir ajustes",
                "Abrir configurações",
                "Открыть настройки",
                "設定を開く",
                "설정 열기",
                "打开设置",
                "開啟設定");
        put("perm_later",
                "Not now",
                "Plus tard",
                "Nicht jetzt",
                "Non ora",
                "Ahora no",
                "Agora não",
                "Не сейчас",
                "後で",
                "나중에",
                "以后再说",
                "稍後");
        put("fps_unl",
                "Refresh rate (experimental)",
                "Fréquence de l'écran (expérimental)",
                "Bildwiederholrate (experimentell)",
                "Frequenza dello schermo (sperimentale)",
                "Frecuencia de pantalla (experimental)",
                "Taxa de atualização (experimental)",
                "Частота экрана (эксперимент.)",
                "リフレッシュレート (実験的)",
                "화면 주사율 (실험적)",
                "屏幕刷新率 (实验性)",
                "螢幕更新率 (實驗性)");
        put("fps_unl_n",
                "Refresh rate (experimental): as many fps as your screen's refresh rate (%d Hz). Above 60 fps the game's physics can misbehave (ladders, jumps, falling, some animations).",
                "Fréquence de l'écran (expérimental) : autant d'IPS que la fréquence de votre écran (%d Hz). Au-delà de 60 IPS, la physique du jeu peut se dérégler (échelles, sauts, chutes, certaines animations).",
                "Bildwiederholrate (experimentell): so viele fps wie die Bildwiederholrate deines Bildschirms (%d Hz). Über 60 fps kann die Physik des Spiels fehlerhaft werden (Leitern, Sprünge, Stürze, manche Animationen).",
                "Frequenza dello schermo (sperimentale): tanti FPS quanti la frequenza del tuo schermo (%d Hz). Oltre 60 FPS la fisica del gioco può comportarsi male (scale, salti, cadute, alcune animazioni).",
                "Frecuencia de pantalla (experimental): tantos FPS como la frecuencia de tu pantalla (%d Hz). Por encima de 60 FPS la física del juego puede fallar (escaleras, saltos, caídas, algunas animaciones).",
                "Taxa de atualização (experimental): tantos FPS quanto a taxa de atualização da tela (%d Hz). Acima de 60 FPS a física do jogo pode falhar (escadas, pulos, quedas, algumas animações).",
                "Частота экрана (эксперимент.): столько FPS, какова частота обновления экрана (%d Гц). Выше 60 FPS физика игры может работать неправильно (лестницы, прыжки, падения, некоторые анимации).",
                "リフレッシュレート (実験的): 画面のリフレッシュレート (%d Hz) と同じ fps。60 fps を超えると、ゲームの物理挙動がおかしくなることがあります (はしご、ジャンプ、落下、一部のアニメーション)。",
                "화면 주사율 (실험적): 화면 주사율(%d Hz)만큼의 fps. 60fps를 넘으면 게임 물리가 이상해질 수 있습니다(사다리, 점프, 낙하, 일부 애니메이션).",
                "屏幕刷新率 (实验性)：帧率与屏幕刷新率 (%d Hz) 相同。超过 60 FPS 时游戏物理可能出错（梯子、跳跃、坠落、部分动画）。",
                "螢幕更新率 (實驗性)：幀率與螢幕更新率 (%d Hz) 相同。超過 60 FPS 時遊戲物理可能出錯（梯子、跳躍、墜落、部分動畫）。");
        put("quit", "Quit", "Quitter", "Beenden", "Esci", "Salir", "Sair", "Выход", "終了", "종료", "退出", "結束");
        put("exit_t", "Exit game", "Quitter le jeu", "Spiel beenden", "Esci dal gioco", "Salir del juego", "Sair do jogo",
                "Выйти из игры", "ゲームを終了", "게임 종료", "退出游戏", "結束遊戲");
        put("exit_q",
                "Close the game now? The game saves automatically; if the saving icon is showing, wait for it to disappear first.",
                "Fermer le jeu maintenant ? Le jeu sauvegarde automatiquement ; si l'icône de sauvegarde est affichée, attendez qu'elle disparaisse.",
                "Spiel jetzt schließen? Das Spiel speichert automatisch; wird das Speichersymbol angezeigt, warte, bis es verschwindet.",
                "Chiudere il gioco ora? Il gioco salva automaticamente; se è visibile l'icona di salvataggio, attendi che scompaia.",
                "¿Cerrar el juego ahora? El juego guarda automáticamente; si se ve el icono de guardado, espera a que desaparezca.",
                "Fechar o jogo agora? O jogo salva automaticamente; se o ícone de salvamento estiver aparecendo, espere ele sumir.",
                "Закрыть игру сейчас? Игра сохраняется автоматически; если виден значок сохранения, дождитесь, пока он исчезнет.",
                "ゲームを終了しますか？ ゲームは自動でセーブされます。セーブ中のアイコンが表示されている場合は、消えるまで待ってください。",
                "지금 게임을 종료할까요? 게임은 자동으로 저장됩니다. 저장 아이콘이 보이면 사라질 때까지 기다리세요.",
                "现在关闭游戏吗？游戏会自动存档；如果正在显示存档图标，请等它消失后再退出。",
                "現在關閉遊戲嗎？遊戲會自動存檔；如果正在顯示存檔圖示，請等它消失後再結束。");
        put("exit_yes", "Exit", "Quitter", "Beenden", "Esci", "Salir", "Sair", "Выйти", "終了", "종료", "退出", "結束");
        put("cancel", "Cancel", "Annuler", "Abbrechen", "Annulla", "Cancelar", "Cancelar", "Отмена", "キャンセル", "취소",
                "取消", "取消");

        // ---- Language tab
        put("lang_n", "The game's text and this menu. The menu changes at once; the game at its next start.",
                "Les textes du jeu et ce menu. Le menu change immédiatement ; le jeu au prochain lancement.",
                "Die Texte des Spiels und dieses Menüs. Das Menü wechselt sofort, das Spiel beim nächsten Start.",
                "I testi del gioco e di questo menu. Il menu cambia subito, il gioco al prossimo avvio.",
                "Los textos del juego y de este menú. El menú cambia al instante; el juego, en el próximo inicio.",
                "Os textos do jogo e deste menu. O menu muda na hora; o jogo, no próximo início.",
                "Тексты игры и этого меню. Меню меняется сразу, игра — при следующем запуске.",
                "ゲームとこのメニューの言語です。メニューはすぐに、ゲームは次回起動時に切り替わります。",
                "게임과 이 메뉴의 언어입니다. 메뉴는 즉시, 게임은 다음 시작 시 바뀝니다.", "游戏和本菜单的语言。菜单立即切换，游戏在下次启动时切换。",
                "遊戲和本選單的語言。選單立即切換，遊戲在下次啟動時切換。");
        put("lang_changed", "The game's language will change the next time you start the game.",
                "La langue du jeu changera au prochain lancement du jeu.",
                "Die Sprache des Spiels ändert sich beim nächsten Start.",
                "La lingua del gioco cambierà al prossimo avvio.",
                "El idioma del juego cambiará la próxima vez que inicies el juego.",
                "O idioma do jogo mudará na próxima vez que você iniciar o jogo.",
                "Язык игры изменится при следующем запуске.", "ゲームの言語は次回起動時に切り替わります。",
                "게임 언어는 다음에 게임을 시작할 때 바뀝니다.", "游戏语言将在下次启动游戏时切换。", "遊戲語言將在下次啟動遊戲時切換。");

        put("tip_swipe", "Or swipe in from the left edge of the screen (or press Back).",
                "Ou balayez depuis le bord gauche de l'écran (ou appuyez sur Retour).",
                "Oder vom linken Bildschirmrand nach rechts wischen (oder Zurück drücken).",
                "Oppure scorri dal bordo sinistro dello schermo (o premi Indietro).",
                "O desliza desde el borde izquierdo de la pantalla (o pulsa Atrás).",
                "Ou deslize a partir da borda esquerda da tela (ou toque em Voltar).",
                "Или проведите от левого края экрана (или нажмите «Назад»).",
                "または画面の左端から右へスワイプ（または「戻る」）。",
                "또는 화면 왼쪽 가장자리에서 오른쪽으로 밀기(또는 뒤로 가기).",
                "或从屏幕左边缘向右滑动（或按返回）。", "或從螢幕左邊緣向右滑動（或按返回）。");
        put("skin_t", "Skin", "Apparence", "Aussehen", "Aspetto", "Aspecto", "Aparência", "Оформление", "スキン",
                "스킨", "外观", "外觀");
        put("skin_n", "The Dark Souls skin is by v39192503-ux. Your own: a folder of PNG images in Download/DSRNative/skins (see README.txt there); it shows up here.",
                "L'apparence Dark Souls est de v39192503-ux. La vôtre : un dossier d'images PNG dans Download/DSRNative/skins (voir README.txt) ; il apparaît ici.",
                "Das Dark-Souls-Aussehen stammt von v39192503-ux. Eigenes: ein Ordner mit PNG-Bildern in Download/DSRNative/skins (siehe README.txt dort); er erscheint hier.",
                "L'aspetto Dark Souls è di v39192503-ux. Il tuo: una cartella di immagini PNG in Download/DSRNative/skins (vedi README.txt); comparirà qui.",
                "El aspecto Dark Souls es de v39192503-ux. El tuyo: una carpeta de imágenes PNG en Download/DSRNative/skins (consulta README.txt); aparecerá aquí.",
                "A aparência Dark Souls é de v39192503-ux. A sua: uma pasta de imagens PNG em Download/DSRNative/skins (veja README.txt); ela aparece aqui.",
                "Оформление Dark Souls — автор v39192503-ux. Своё: папка с PNG-изображениями в Download/DSRNative/skins (см. README.txt там); оно появится здесь.",
                "Dark Souls スキンの作者は v39192503-ux です。自作スキン：Download/DSRNative/skins に PNG 画像のフォルダーを置くと（README.txt 参照）ここに表示されます。",
                "Dark Souls 스킨 제작: v39192503-ux. 나만의 스킨: Download/DSRNative/skins에 PNG 이미지 폴더를 넣으면(README.txt 참고) 여기에 표시됩니다.",
                "Dark Souls 外观作者：v39192503-ux。自制外观：在 Download/DSRNative/skins 放一个 PNG 图片文件夹（见其中的 README.txt），即会显示在这里。",
                "Dark Souls 外觀作者：v39192503-ux。自製外觀：在 Download/DSRNative/skins 放一個 PNG 圖片資料夾（見其中的 README.txt），即會顯示在這裡。");
        put("skin_ds", "Dark Souls", "Dark Souls", "Dark Souls", "Dark Souls", "Dark Souls", "Dark Souls", "Dark Souls",
                "Dark Souls", "Dark Souls", "Dark Souls", "Dark Souls");
        put("skin_classic", "Classic", "Classique", "Klassisch", "Classico", "Clásico", "Clássico", "Классическое",
                "クラシック", "클래식", "经典", "經典");
        put("cheat_crash_t", "Cheats turned off", "Codes de triche désactivés", "Cheats ausgeschaltet",
                "Trucchi disattivati", "Trucos desactivados", "Trapaças desligadas", "Читы отключены",
                "チートをオフにしました", "치트를 껐습니다", "已关闭作弊码", "已關閉作弊碼");
        put("cheat_crash", "The game crashed last time soon after these cheats started: %s.\n\nThey have been turned off so the game can run. Cheats made for another version or edition of the game (or that change its code in ways DSR Native does not support) often crash it. You can turn them back on in the Cheats tab.",
                "Le jeu a planté la dernière fois peu après le démarrage de ces codes : %s.\n\nIls ont été désactivés pour que le jeu puisse tourner. Les codes faits pour une autre version ou édition du jeu (ou qui modifient son code d'une façon que DSR Native ne prend pas en charge) le font souvent planter. Vous pouvez les réactiver dans l'onglet Codes de triche.",
                "Das Spiel ist beim letzten Mal kurz nach dem Start dieser Cheats abgestürzt: %s.\n\nSie wurden ausgeschaltet, damit das Spiel läuft. Cheats für eine andere Version oder Edition des Spiels (oder die seinen Code auf eine Weise ändern, die DSR Native nicht unterstützt) bringen es oft zum Absturz. Im Cheats-Tab kannst du sie wieder einschalten.",
                "L'ultima volta il gioco si è bloccato poco dopo l'avvio di questi trucchi: %s.\n\nSono stati disattivati perché il gioco possa funzionare. I trucchi creati per un'altra versione o edizione del gioco (o che ne modificano il codice in modi non supportati da DSR Native) spesso lo fanno bloccare. Puoi riattivarli nella scheda Trucchi.",
                "La última vez el juego se cerró poco después de que empezaran estos trucos: %s.\n\nSe han desactivado para que el juego funcione. Los trucos hechos para otra versión o edición del juego (o que cambian su código de formas que DSR Native no admite) suelen cerrarlo. Puedes volver a activarlos en la pestaña Trucos.",
                "Da última vez o jogo travou logo depois que estas trapaças começaram: %s.\n\nElas foram desligadas para que o jogo funcione. Trapaças feitas para outra versão ou edição do jogo (ou que mudam o código dele de formas que o DSR Native não suporta) costumam travá-lo. Você pode ligá-las de novo na aba Trapaças.",
                "В прошлый раз игра вылетела вскоре после запуска этих читов: %s.\n\nОни отключены, чтобы игра могла работать. Читы для другой версии или издания игры (или меняющие её код так, как DSR Native не поддерживает) часто приводят к вылету. Включить их снова можно на вкладке «Читы».",
                "前回、これらのチートの開始直後にゲームがクラッシュしました：%s。\n\nゲームを動かせるようオフにしました。別のバージョンやエディション用のチート（または DSR Native が対応しない形でコードを変更するもの）はクラッシュの原因になりがちです。チートタブで再びオンにできます。",
                "지난번에 이 치트들이 시작된 직후 게임이 종료되었습니다: %s.\n\n게임이 실행되도록 껐습니다. 다른 버전이나 에디션용 치트(또는 DSR Native가 지원하지 않는 방식으로 코드를 바꾸는 치트)는 자주 게임을 종료시킵니다. 치트 탭에서 다시 켤 수 있습니다.",
                "上次这些作弊码开始运行后不久游戏就崩溃了：%s。\n\n已将它们关闭，以便游戏可以运行。为其他版本或版本类型制作的作弊码（或以 DSR Native 不支持的方式修改游戏代码的作弊码）经常导致崩溃。可在“作弊码”标签中重新打开。",
                "上次這些作弊碼開始執行後不久遊戲就當機了：%s。\n\n已將它們關閉，讓遊戲可以執行。為其他版本或版本類型製作的作弊碼（或以 DSR Native 不支援的方式修改遊戲程式碼的作弊碼）經常導致當機。可在「作弊碼」分頁中重新開啟。");
        // ---- First launch
        put("tip_t", "Settings menu", "Menu des paramètres", "Einstellungsmenü", "Menu impostazioni", "Menú de ajustes",
                "Menu de configurações", "Меню настроек", "設定メニュー", "설정 메뉴", "设置菜单", "設定選單");
        put("tip",
                "Hold − and + together for one second to open the settings menu, on a controller or the touch controls.",
                "Maintenez − et + ensemble une seconde pour ouvrir le menu des paramètres, sur une manette ou les commandes tactiles.",
                "Halte − und + zusammen eine Sekunde lang gedrückt, um das Einstellungsmenü zu öffnen – am Controller oder an der Touch-Steuerung.",
                "Tieni premuti − e + insieme per un secondo per aprire il menu impostazioni, sul controller o sui controlli touch.",
                "Mantén − y + a la vez durante un segundo para abrir el menú de ajustes, en un mando o en los controles táctiles.",
                "Segure − e + juntos por um segundo para abrir o menu de configurações, no controle ou nos controles de toque.",
                "Удерживайте − и + одновременно одну секунду, чтобы открыть меню настроек — на геймпаде или сенсорном управлении.",
                "コントローラーまたはタッチ操作で − と + を同時に1秒間長押しすると、設定メニューが開きます。",
                "컨트롤러나 터치 조작에서 − 와 + 를 동시에 1초 동안 누르면 설정 메뉴가 열립니다.",
                "在手柄或触控操作上同时按住 − 和 + 一秒，即可打开设置菜单。", "在手把或觸控操作上同時按住 − 和 + 一秒，即可開啟設定選單。");
    }
}
