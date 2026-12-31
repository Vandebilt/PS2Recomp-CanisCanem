#pragma once

namespace launcher
{
    // All that the window says. %s: what is said of it in each case. %g: the game, with the disc that it needs.
    struct Texts
    {
        const wchar_t *subtitle, *chooseTitle, *chooseBody, *choose, *chooseOther, *change;
        const wchar_t *checking, *ready, *readyHint, *play, *preparing, *preparingBody, *copying, *copyingBody, *starting, *startingBody;
        const wchar_t *wrong, *missing, *notDisc, *compressed, *cutShort, *otherGame, *changed;
        const wchar_t *failed, *closed, *noProgram, *noVulkan, *oldProcessor, *noRoom, *cannotWrite, *crashed, *openLog;
        const wchar_t *saves, *otherLanguage, *notice, *images, *allFiles, *unitedStates, *europe, *japan;
    };

    inline constexpr Texts kEnglish = {
        .subtitle = L"Your PlayStation 2 disc, played on Windows.",
        .chooseTitle = L"Your copy of the game",
        .chooseBody = L"Choose the ISO file of your disc of %g, or drag it here.",
        .choose = L"Choose the ISO…",
        .chooseOther = L"Choose another ISO…",
        .change = L"Change ISO…",
        .checking = L"Checking your ISO…",
        .ready = L"Ready to play",
        .readyHint = L"In the game: F4 shows the keys, F10 opens the settings and F11 changes between window and full screen.",
        .play = L"Play",
        .preparing = L"Getting the game ready…",
        .preparingBody = L"Only this first time.",
        .copying = L"Copying your disc…",
        .copyingBody = L"Windows could not mount the ISO, so its files are copied, only once. It takes 4 GB.",
        .starting = L"Opening the game…",
        .startingBody = L"Its window comes up in a few seconds.",
        .wrong = L"That one does not work",
        .missing = L"That file is not there any more, or it cannot be read. Choose the ISO again.",
        .notDisc = L"That file is not the ISO of a disc.",
        .compressed = L"It is compressed (%s). Extract it, and choose the ISO that comes out.",
        .cutShort = L"The ISO is not complete: %s are missing. Make the copy of your disc again.",
        .otherGame = L"That disc is another one (%s). This launcher only opens %g.",
        .changed = L"That ISO has been modified. An untouched copy of your disc is needed.",
        .failed = L"It could not be opened",
        .closed = L"The game closed",
        .noProgram = L"A part of this folder is missing: %s. Copy the whole folder again.",
        .noVulkan = L"Your graphics card has no Vulkan. Update its driver and try again.",
        .oldProcessor = L"This processor is too old: one with AVX2 is needed (from 2013 on).",
        .noRoom = L"There is no room to copy the disc: 4 GB are needed.",
        .cannotWrite = L"Windows does not let me write in %s.",
        .crashed = L"It ended by itself (code %s). Its log may say why.",
        .openLog = L"Open the log",
        .saves = L"Folder of the saved games",
        .otherLanguage = L"Español",
        .notice = L"The game does not come with this program: your own disc is needed.",
        .images = L"Images of a disc",
        .allFiles = L"All files",
        .unitedStates = L"United States",
        .europe = L"Europe",
        .japan = L"Japan",
    };

    inline constexpr Texts kSpanish = {
        .subtitle = L"Tu disco de PlayStation 2, jugado en Windows.",
        .chooseTitle = L"Tu copia del juego",
        .chooseBody = L"Elige el archivo ISO de tu disco de %g, o arrástralo aquí.",
        .choose = L"Elegir el ISO…",
        .chooseOther = L"Elegir otro ISO…",
        .change = L"Cambiar ISO…",
        .checking = L"Comprobando tu ISO…",
        .ready = L"Listo para jugar",
        .readyHint = L"En el juego: F4 enseña las teclas, F10 abre los ajustes y F11 cambia entre ventana y pantalla completa.",
        .play = L"Jugar",
        .preparing = L"Preparando el juego…",
        .preparingBody = L"Solo pasa esta primera vez.",
        .copying = L"Copiando tu disco…",
        .copyingBody = L"Windows no pudo montar el ISO, así que copio sus archivos, una sola vez. Ocupan 4 GB.",
        .starting = L"Abriendo el juego…",
        .startingBody = L"Su ventana sale en unos segundos.",
        .wrong = L"Ese no sirve",
        .missing = L"Ese archivo ya no está, o no se puede leer. Elige el ISO otra vez.",
        .notDisc = L"Ese archivo no es el ISO de un disco.",
        .compressed = L"Está comprimido (%s). Descomprímelo y elige el ISO que salga.",
        .cutShort = L"El ISO está incompleto: le faltan %s. Vuelve a copiarlo de tu disco.",
        .otherGame = L"Ese disco es otro (%s). Este lanzador solo abre %g.",
        .changed = L"Ese ISO está modificado. Hace falta una copia sin cambios de tu disco.",
        .failed = L"No se pudo abrir",
        .closed = L"El juego se cerró",
        .noProgram = L"Falta una parte de esta carpeta: %s. Vuelve a copiar la carpeta entera.",
        .noVulkan = L"Tu tarjeta gráfica no tiene Vulkan. Actualiza su controlador y prueba otra vez.",
        .oldProcessor = L"Este procesador es demasiado antiguo: hace falta uno con AVX2 (de 2013 en adelante).",
        .noRoom = L"No hay sitio para copiar el disco: hacen falta 4 GB.",
        .cannotWrite = L"Windows no me deja escribir en %s.",
        .crashed = L"Se cerró solo (código %s). El registro puede decir por qué.",
        .openLog = L"Abrir el registro",
        .saves = L"Carpeta de partidas",
        .otherLanguage = L"English",
        .notice = L"Este programa no trae el juego: hace falta tu propio disco.",
        .images = L"Imágenes de disco",
        .allFiles = L"Todos los archivos",
        .unitedStates = L"Estados Unidos",
        .europe = L"Europa",
        .japan = L"Japón",
    };
}
