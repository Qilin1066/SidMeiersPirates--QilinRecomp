// What the iPad's and iPhone's app says before the game runs, in the languages of the Android app's screen: the system
// draws these messages, so they may be in any script. No system header: platform_tests reads them too.
#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace qilin::platform::ios {

enum class Text : size_t {
    NoGame, NoGameMore, Several, SeveralMore, CheckAgain, Quit, Stopped, StoppedBefore, NotStarted, LogAt, LastLogAt, Count
};

// (%s: the game's name, a folder or a number, as each says.)
inline constexpr std::array<std::string_view, 8> kIosLanguages = {"en", "de", "es", "fr", "it", "ja", "ko", "zh"};
inline constexpr std::string_view kIosTexts[size_t(Text::Count)][kIosLanguages.size()] = {
    {"No game yet", "Noch kein Spiel", "Aún no hay juego", "Pas encore de jeu", "Nessun gioco", "ゲームがありません", "게임이 없습니다", "尚无游戏"},
    {"The game's files aren't here yet. Put the folder of your own copy of the game (the one holding Pirates!.exe) in this app's folder. The Mac app's \"Play on iPad\" copies it there; the Files app can too. Then press Check again.",
     "Die Spieldateien sind noch nicht hier. Lege den Ordner deiner eigenen Kopie des Spiels (den mit Pirates!.exe) in den Ordner dieser App. „Play on iPad“ der Mac-App kopiert ihn dorthin, die Dateien-App kann es auch. Tippe dann auf „Erneut prüfen“.",
     "Los archivos del juego aún no están aquí. Pon la carpeta de tu copia del juego (la que contiene Pirates!.exe) en la carpeta de esta app. «Play on iPad», en la app del Mac, la copia allí; la app Archivos también puede. Después toca «Comprobar de nuevo».",
     "Les fichiers du jeu ne sont pas encore là. Placez le dossier de votre copie du jeu (celui qui contient Pirates!.exe) dans le dossier de cette app. « Play on iPad », dans l'app du Mac, l'y copie ; l'app Fichiers le peut aussi. Touchez ensuite « Vérifier de nouveau ».",
     "I file del gioco non sono ancora qui. Metti la cartella della tua copia del gioco (quella con Pirates!.exe) nella cartella di questa app. «Play on iPad» dell'app per Mac la copia lì; può farlo anche l'app File. Poi tocca «Controlla di nuovo».",
     "ゲームのファイルがまだありません。お持ちのゲームのフォルダ（Pirates!.exe があるもの）を、このアプリのフォルダに入れてください。Mac 用アプリの「Play on iPad」か、ファイルアプリでコピーできます。その後「もう一度確認」を押してください。",
     "게임 파일이 아직 없습니다. 가지고 있는 게임의 폴더(Pirates!.exe가 있는 폴더)를 이 앱의 폴더에 넣으세요. Mac 앱의 ‘Play on iPad’나 파일 앱으로 복사할 수 있습니다. 그런 다음 ‘다시 확인’을 누르세요.",
     "这里还没有游戏文件。请将你自己的游戏文件夹（含有 Pirates!.exe 的那个）放入本应用的文件夹。可用 Mac 应用的“Play on iPad”复制，也可用“文件”应用。然后点按“再次检查”。"},
    {"Which game folder?", "Welcher Spielordner?", "¿Qué carpeta del juego?", "Quel dossier du jeu ?", "Quale cartella del gioco?", "どのゲームフォルダを使いますか？", "어느 게임 폴더를 쓸까요?", "使用哪个游戏文件夹？"},
    {"There is more than one copy of the game in this app's folder. Choose the one to play. It is used from now on, until you rename or delete it in the Files app.",
     "Im Ordner dieser App liegt mehr als eine Kopie des Spiels. Wähle die, die du spielen willst. Sie wird von nun an benutzt, bis du sie in der Dateien-App umbenennst oder löschst.",
     "En la carpeta de esta app hay más de una copia del juego. Elige cuál jugar. Se usará a partir de ahora, hasta que la renombres o borres en la app Archivos.",
     "Le dossier de cette app contient plusieurs copies du jeu. Choisissez celle à jouer. Elle sert désormais, jusqu'à ce que vous la renommiez ou la supprimiez dans l'app Fichiers.",
     "Nella cartella di questa app ci sono più copie del gioco. Scegli quella da giocare. Verrà usata da ora in poi, finché non la rinomini o elimini nell'app File.",
     "このアプリのフォルダにゲームのコピーが複数あります。遊ぶものを選んでください。ファイルアプリで名前を変えるか削除するまで、今後もそれを使います。",
     "이 앱의 폴더에 게임 사본이 여러 개 있습니다. 플레이할 것을 선택하세요. 파일 앱에서 이름을 바꾸거나 삭제할 때까지 계속 사용합니다.",
     "本应用的文件夹中有多份游戏。请选择要玩的那一份。此后会一直使用它，直到你在“文件”应用中将其重命名或删除。"},
    {"Check again", "Erneut prüfen", "Comprobar de nuevo", "Vérifier de nouveau", "Controlla di nuovo", "もう一度確認", "다시 확인", "再次检查"},
    {"Quit", "Beenden", "Salir", "Quitter", "Esci", "終了", "종료", "退出"},
    {"%s stopped", "%s wurde beendet", "%s se ha detenido", "%s s'est arrêté", "%s si è interrotto", "%s が停止しました", "%s이(가) 멈췄습니다", "%s 已停止"},
    {"%s stopped last time", "%s wurde letztes Mal unerwartet beendet", "%s se detuvo la última vez", "%s s'est arrêté la dernière fois", "%s si era interrotto l'ultima volta", "%s は前回停止しました", "지난번에 %s이(가) 멈췄습니다", "%s 上次意外停止"},
    {"The game couldn't start (code %s). The log says why.", "Das Spiel konnte nicht starten (Code %s). Das Protokoll sagt, warum.",
     "El juego no pudo arrancar (código %s). El registro dice por qué.", "Le jeu n'a pas pu démarrer (code %s). Le journal dit pourquoi.",
     "Il gioco non è riuscito ad avviarsi (codice %s). Il registro spiega perché.", "ゲームを起動できませんでした（コード %s）。理由はログにあります。",
     "게임을 시작할 수 없었습니다(코드 %s). 이유는 로그에 있습니다.", "游戏无法启动（代码 %s）。日志中有原因。"},
    {"The log is in the game's folder in the Files app: %s", "Das Protokoll liegt im Ordner des Spiels in der Dateien-App: %s",
     "El registro está en la carpeta del juego, en la app Archivos: %s", "Le journal est dans le dossier du jeu, dans l'app Fichiers : %s",
     "Il registro è nella cartella del gioco, nell'app File: %s", "ログはファイルアプリのゲームのフォルダにあります: %s",
     "로그는 파일 앱의 게임 폴더에 있습니다: %s", "日志位于“文件”应用的游戏文件夹中：%s"},
    {"That run's log is in the game's folder in the Files app: %s", "Das Protokoll von damals liegt im Ordner des Spiels in der Dateien-App: %s",
     "El registro de esa vez está en la carpeta del juego, en la app Archivos: %s", "Le journal de cette fois-là est dans le dossier du jeu, dans l'app Fichiers : %s",
     "Il registro di quella volta è nella cartella del gioco, nell'app File: %s", "そのときのログはファイルアプリのゲームのフォルダにあります: %s",
     "그때의 로그는 파일 앱의 게임 폴더에 있습니다: %s", "当时的日志位于“文件”应用的游戏文件夹中：%s"},
};

// `language`: the system's code ("de", "zh"); English for one that isn't here.
inline std::string ios_text(Text which, std::string_view language, std::string_view with = {}) {
    size_t at = 0;
    for (size_t k = 0; k < kIosLanguages.size(); ++k)
        if (kIosLanguages[k] == language) at = k;
    std::string text(kIosTexts[size_t(which)][at]);
    if (const size_t gap = text.find("%s"); gap != std::string::npos) text.replace(gap, 2, with);
    return text;
}

}  // namespace qilin::platform::ios
