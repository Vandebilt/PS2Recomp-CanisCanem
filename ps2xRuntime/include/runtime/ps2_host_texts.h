#ifndef PS2_HOST_TEXTS_H
#define PS2_HOST_TEXTS_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

// What the window writes over the game (settings, keys, help) in several languages. The code has the English text, which is also
// how the others are found.
namespace ps2_host
{
    enum class Language : int
    {
        English,
        Spanish,
        French,
        German,
        Italian,
        Portuguese,
        count
    };
    inline constexpr size_t kLanguages = static_cast<size_t>(Language::count);

    // How the files with the texts of a game are called.
    inline constexpr std::array<const char *, kLanguages> kLanguageCodes = {"en", "es", "fr", "de", "it", "pt"};

    using Phrase = std::array<const char *, kLanguages>;

    inline constexpr Phrase kPhrases[] = {
        // the rows of the settings
        {"Settings", "Ajustes", "Réglages", "Einstellungen", "Impostazioni", "Ajustes"},
        {"Language", "Idioma", "Langue", "Sprache", "Lingua", "Idioma"},
        {"As in Windows", "El de Windows", "Celle de Windows", "Wie in Windows", "Quella di Windows", "O do Windows"},
        {"That of the menu, at once; of the game, if it is translated, the next time it opens.",
         "El del menú, al momento; el del juego, si está traducido, la próxima vez que lo abras.",
         "Celle du menu, tout de suite ; celle du jeu, s'il est traduit, à la prochaine ouverture.",
         "Im Menü sofort; im Spiel, falls es übersetzt ist, beim nächsten Start.",
         "Quella del menu subito; quella del gioco, se è tradotto, alla prossima apertura.",
         "O do menu, na hora; o do jogo, se estiver traduzido, na próxima vez que abrir."},
        {"Graphics", "Gráficos", "Graphismes", "Grafik", "Grafica", "Gráficos"},
        {"How the pictures are drawn.", "Cómo se dibujan las imágenes.", "La façon de dessiner les images.", "Wie die Bilder gezeichnet werden.", "Come si disegnano le immagini.",
         "Como as imagens são desenhadas."},
        {"Native", "Nativos", "Natifs", "Nativ", "Nativa", "Nativos"},
        {"The graphics card draws at the size of the window: the sharpest, and by far the fastest.",
         "La tarjeta dibuja al tamaño de la ventana: lo más nítido y, con diferencia, lo más rápido.",
         "La carte dessine à la taille de la fenêtre : le plus net et, de loin, le plus rapide.",
         "Die Grafikkarte zeichnet in der Größe des Fensters: am schärfsten und bei Weitem am schnellsten.",
         "La scheda disegna alla misura della finestra: il più nitido e di gran lunga il più veloce.",
         "A placa desenha no tamanho da janela: o mais nítido e, de longe, o mais rápido."},
        {"As the console", "Como la consola", "Comme la console", "Wie die Konsole", "Come la console", "Como o console"},
        {"Works out every point as the PS2 did: exact and much slower. For when something looks wrong.",
         "Calcula cada punto como la PS2: exacto y mucho más lento. Por si algo se ve mal.",
         "Calcule chaque point comme la PS2 : exact et bien plus lent. Au cas où quelque chose serait mal affiché.",
         "Berechnet jeden Punkt wie die PS2: genau und viel langsamer. Falls etwas falsch aussieht.",
         "Calcola ogni punto come la PS2: esatto e molto più lento. Se qualcosa si vede male.",
         "Calcula cada ponto como o PS2: exato e muito mais lento. Caso algo apareça errado."},
        {"Internal resolution", "Resolución interna", "Résolution interne", "Interne Auflösung", "Risoluzione interna", "Resolução interna"},
        {"The sharpness, at most: it goes down by itself while the graphics card cannot keep up.",
         "La nitidez máxima: baja sola mientras la tarjeta gráfica no llegue.",
         "La netteté maximale : elle baisse seule si la carte graphique ne suit pas.",
         "Die höchste Schärfe: Sie sinkt von selbst, wenn die Grafikkarte nicht mitkommt.",
         "La nitidezza massima: scende da sola se la scheda grafica non ce la fa.",
         "A nitidez máxima: baixa sozinha se a placa de vídeo não aguentar."},
        {"Automatic", "Automática", "Automatique", "Automatisch", "Automatica", "Automática"},
        {"2560 x 1792, or 1280 x 896 while the graphics card cannot keep up.",
         "2560 x 1792, y baja sola a 1280 x 896 si la tarjeta gráfica no llega.",
         "2560 x 1792, ou 1280 x 896 tant que la carte graphique ne suit pas.",
         "2560 x 1792, oder 1280 x 896, solange die Grafikkarte nicht mitkommt.",
         "2560 x 1792, o 1280 x 896 finché la scheda grafica non ce la fa.",
         "2560 x 1792, ou 1280 x 896 enquanto a placa de vídeo não aguentar."},
        {"640 x 448 (PS2)", "640 x 448 (PS2)", "640 x 448 (PS2)", "640 x 448 (PS2)", "640 x 448 (PS2)", "640 x 448 (PS2)"},
        {"The resolution of the console.", "La de la consola.", "Celle de la console.", "Die der Konsole.", "Quella della console.", "A do console."},
        {"2560 x 1792 maximum", "2560 x 1792 máxima", "2560 x 1792 maximale", "2560 x 1792 maximal", "2560 x 1792 massima", "2560 x 1792 máxima"},
        {"Twice the work for the graphics card: few can keep up with it.",
         "Exige el doble a la tarjeta gráfica: pocas llegan.",
         "Deux fois plus de travail pour la carte graphique : peu y arrivent.",
         "Doppelte Arbeit für die Grafikkarte: Nur wenige schaffen das.",
         "Il doppio del lavoro per la scheda grafica: poche ci riescono.",
         "O dobro de trabalho para a placa de vídeo: poucas aguentam."},
        {"Display", "Pantalla", "Affichage", "Anzeige", "Schermo", "Tela"},
        {"The whole screen, or a window (F11).", "A pantalla completa o dentro de una ventana (F11).", "En plein écran ou dans une fenêtre (F11).",
         "Im Vollbild oder in einem Fenster (F11).", "A schermo intero o in una finestra (F11).", "Em tela cheia ou em uma janela (F11)."},
        {"Window", "Ventana", "Fenêtre", "Fenster", "Finestra", "Janela"},
        {"Borderless window", "Ventana sin bordes", "Fenêtre sans bordure", "Randloses Fenster", "Finestra senza bordi", "Janela sem bordas"},
        {"Fills the screen without changing it: nothing blinks (F11: window).", "Ocupa toda la pantalla sin cambiarla: nada parpadea (F11: ventana).",
         "Occupe tout l'écran sans le changer : rien ne clignote (F11 : fenêtre).", "Füllt den Bildschirm, ohne ihn umzustellen: Nichts flackert (F11: Fenster).",
         "Occupa tutto lo schermo senza cambiarlo: nulla sfarfalla (F11: finestra).", "Ocupa a tela toda sem mudá-la: nada pisca (F11: janela)."},
        {"Full screen", "Completa", "Plein écran", "Vollbild", "Schermo intero", "Tela cheia"},
        {"The monitor goes to the rate of the pictures, so that all last the same; it blinks on opening and closing.",
         "El monitor se pone al ritmo de las imágenes y todas duran lo mismo; parpadea al abrir y al cerrar.",
         "L'écran suit le rythme des images, qui durent toutes autant ; il clignote à l'ouverture et à la fermeture.",
         "Der Monitor folgt dem Takt der Bilder, alle dauern gleich lang; er flackert beim Öffnen und Schließen.",
         "Il monitor segue il ritmo delle immagini, che durano tutte uguale; sfarfalla all'apertura e alla chiusura.",
         "O monitor segue o ritmo dos quadros, que duram todos o mesmo; pisca ao abrir e ao fechar."},
        {"Window size", "Tamaño de la ventana", "Taille de la fenêtre", "Fenstergröße", "Dimensione della finestra", "Tamanho da janela"},
        {"Only when the game is in a window.", "Solo cuando el juego va dentro de una ventana.", "Seulement quand le jeu est dans une fenêtre.",
         "Nur wenn das Spiel in einem Fenster läuft.", "Solo quando il gioco è in una finestra.", "Só quando o jogo está em uma janela."},
        {"Antialiasing", "Antialiasing", "Anticrénelage", "Kantenglättung", "Antialiasing", "Antialiasing"},
        {"Smooths the steps of leaves, fences and roofs (F5: next).", "Quita los escalones de hojas, vallas y tejados (F5: siguiente).",
         "Lisse les marches des feuilles, grilles et toits (F5 : suivant).", "Glättet die Treppen an Blättern, Zäunen und Dächern (F5: weiter).",
         "Leviga i gradini di foglie, recinti e tetti (F5: successivo).", "Suaviza os degraus de folhas, cercas e telhados (F5: próximo)."},
        {"None", "Ninguno", "Aucun", "Keine", "Nessuno", "Nenhum"},
        {"The edges as they come, with their steps (F5: next).", "Los bordes tal como salen, con sus escalones (F5: siguiente).",
         "Les contours tels quels, avec leurs marches (F5 : suivant).", "Die Kanten, wie sie sind, mit ihren Treppen (F5: weiter).",
         "I bordi così come sono, con i loro gradini (F5: successivo).", "As bordas como são, com seus degraus (F5: próximo)."},
        {"Fast FXAA", "FXAA rápido", "FXAA rapide", "FXAA schnell", "FXAA veloce", "FXAA rápido"},
        {"Blurs a little along the edges (F5: next).", "Difumina un poco a lo largo de los bordes (F5: siguiente).",
         "Estompe un peu le long des contours (F5 : suivant).", "Verwischt ein wenig entlang der Kanten (F5: weiter).",
         "Sfuma un poco lungo i bordi (F5: successivo).", "Desfoca um pouco ao longo das bordas (F5: próximo)."},
        {"Quality FXAA", "FXAA de calidad", "FXAA de qualité", "FXAA hohe Qualität", "FXAA di qualità", "FXAA de qualidade"},
        {"Follows each edge to its end: long lines come out cleaner (F5: next).", "Sigue cada borde hasta el final: líneas largas más limpias (F5: siguiente).",
         "Suit chaque contour jusqu'au bout : longues lignes plus nettes (F5 : suivant).", "Folgt jeder Kante bis zum Ende: saubere lange Linien (F5: weiter).",
         "Segue ogni bordo fino in fondo: linee lunghe più pulite (F5: successivo).", "Segue cada borda até o fim: linhas longas mais limpas (F5: próximo)."},
        {"Morphological (as SMAA)", "Morfológico (tipo SMAA)", "Morphologique (type SMAA)", "Morphologisch (wie SMAA)", "Morfologico (tipo SMAA)",
         "Morfológico (tipo SMAA)"},
        {"Redraws the shape of the edges and leaves the textures alone (F5: next).", "Redibuja la forma de los bordes y respeta las texturas (F5: siguiente).",
         "Redessine la forme des contours et respecte les textures (F5 : suivant).", "Zeichnet die Kanten nach und lässt die Texturen in Ruhe (F5: weiter).",
         "Ridisegna la forma dei bordi e rispetta le texture (F5: successivo).", "Redesenha a forma das bordas e respeita as texturas (F5: próximo)."},
        {"Supersampling (SSAA)", "Supermuestreo (SSAA)", "Suréchantillonnage (SSAA)", "Supersampling (SSAA)", "Supercampionamento (SSAA)", "Superamostragem (SSAA)"},
        {"Averages more points: the steadiest and softest, and the most work (F5: next).", "Promedia más puntos: lo más estable y suave, y lo que más exige (F5: siguiente).",
         "Moyenne plus de points : le plus stable et doux, et le plus exigeant (F5 : suivant).", "Mittelt mehr Punkte: am ruhigsten und weichsten, am aufwendigsten (F5: weiter).",
         "Fa la media di più punti: il più stabile e morbido, e il più pesante (F5: successivo).", "Calcula a média de mais pontos: o mais estável e suave, e o mais pesado (F5: próximo)."},
        {"Sharp texts and menus", "Textos y menús nítidos", "Textes et menus nets", "Scharfe Texte und Menüs", "Testi e menu nitidi", "Textos e menus nítidos"},
        {"Redraws the outlines of letters, radar and icons, which the game has very small.", "Vuelve a trazar letras, radar e iconos, que el juego tiene muy pequeños.",
         "Retrace les lettres, le radar et les icônes, très petits dans le jeu.", "Zeichnet Buchstaben, Radar und Symbole neu, die im Spiel sehr klein sind.",
         "Ridisegna lettere, radar e icone, che nel gioco sono molto piccoli.", "Redesenha letras, radar e ícones, que no jogo são muito pequenos."},
        {"Motion blur", "Desenfoque de movimiento", "Flou de mouvement", "Bewegungsunschärfe", "Sfocatura di movimento", "Desfoque de movimento"},
        {"What moves leaves a trail, as in films (F7).", "Lo que se mueve deja estela, como en el cine (F7).", "Ce qui bouge laisse une traînée, comme au cinéma (F7).",
         "Was sich bewegt, zieht eine Spur, wie im Kino (F7).", "Ciò che si muove lascia una scia, come al cinema (F7).", "O que se move deixa um rastro, como no cinema (F7)."},
        {"Soft", "Suave", "Léger", "Leicht", "Leggera", "Suave"},
        {"Medium", "Medio", "Moyen", "Mittel", "Media", "Médio"},
        {"Strong", "Fuerte", "Fort", "Stark", "Forte", "Forte"},
        {"Distance blur", "Desenfoque de lejanía", "Flou au loin", "Unschärfe in der Ferne", "Sfocatura in lontananza", "Desfoque ao longe"},
        {"The game's own, which at this resolution is seen double (F6).", "El original del juego, que a esta resolución se ve doble (F6).",
         "Celui du jeu, qui à cette résolution se voit double (F6).", "Die des Spiels, die in dieser Auflösung doppelt erscheint (F6).",
         "Quella del gioco, che a questa risoluzione si vede doppia (F6).", "O original do jogo, que nesta resolução aparece dobrado (F6)."},
        {"Pictures per second", "Imágenes por segundo", "Images par seconde", "Bilder pro Sekunde", "Immagini al secondo", "Quadros por segundo"},
        {"The more, the smoother; 30 is as on the console (F3).", "Cuantas más, más fluido; 30 es como en la consola (F3).", "Plus il y en a, plus c'est fluide ; 30 : la console (F3).",
         "Je mehr, desto flüssiger; 30 ist wie auf der Konsole (F3).", "Più sono, più è fluido; 30 è come sulla console (F3).", "Quanto mais, mais fluido; 30 é como no console (F3)."},
        {"For a computer with nothing else to do: close browsers and videos.", "Para un PC sin nada más que hacer: cierra navegadores y vídeos.",
         "Pour un PC qui ne fait rien d'autre : fermez navigateurs et vidéos.", "Für einen PC, der sonst nichts tut: Browser und Videos schließen.",
         "Per un PC che non fa altro: chiudi browser e video.", "Para um PC sem mais nada a fazer: feche navegadores e vídeos."},
        {"It drops a little where there are many people.", "Baja un poco donde hay mucha gente.", "Baisse un peu là où il y a du monde.",
         "Wo viele Leute sind, sinkt es etwas.", "Cala un po' dove c'è molta gente.", "Cai um pouco onde há muita gente."},
        {"Things in the distance", "Cosas a lo lejos", "Choses au loin", "Dinge in der Ferne", "Cose in lontananza", "Coisas ao longe"},
        {"How far away things and people appear.", "A qué distancia aparecen las cosas y la gente.", "À quelle distance apparaissent les choses et les gens.",
         "In welcher Entfernung Dinge und Leute erscheinen.", "A che distanza appaiono le cose e la gente.", "A que distância aparecem as coisas e as pessoas."},
        {"Auto", "Automático", "Auto", "Automatisch", "Automatico", "Automático"},
        {"People half as far again; things, as far as this PC can without losing pictures.",
         "La gente, la mitad más lejos; las cosas, lo que este PC aguante sin perder imágenes.",
         "Les gens, moitié plus loin ; les choses, autant que ce PC le peut sans perdre d'images.",
         "Leute um die Hälfte weiter; Dinge so weit, wie dieser PC es ohne Bildverlust schafft.",
         "La gente, la metà più lontano; le cose, finché questo PC regge senza perdere immagini.",
         "As pessoas, metade mais longe; as coisas, até onde este PC aguentar sem perder quadros."},
        {"People appear at 25 metres and go at 55.", "La gente aparece a 25 metros y se va a los 55.", "Les gens apparaissent à 25 mètres et partent à 55.",
         "Leute erscheinen in 25 Metern und gehen bei 55.", "La gente appare a 25 metri e se ne va a 55.", "As pessoas aparecem a 25 metros e somem a 55."},
        {"Farther", "Más lejos", "Plus loin", "Weiter weg", "Più lontano", "Mais longe"},
        {"Half as far again: people appear at 38 metres and go at 83.", "La mitad más: la gente aparece a 38 metros y se va a los 83.",
         "La moitié en plus : les gens apparaissent à 38 mètres et partent à 83.", "Um die Hälfte weiter: Leute erscheinen in 38 Metern und gehen bei 83.",
         "La metà in più: la gente appare a 38 metri e se ne va a 83.", "Metade a mais: as pessoas aparecem a 38 metros e somem a 83."},
        {"Far away", "Muy lejos", "Très loin", "Sehr weit weg", "Molto lontano", "Muito longe"},
        {"Things twice as far, people as in the one before. The pictures per second may drop.",
         "Las cosas, al doble; la gente, como en la anterior. Pueden bajar las imágenes por segundo.",
         "Les choses, au double ; les gens, comme avant. Les images par seconde peuvent baisser.",
         "Dinge doppelt so weit, Leute wie zuvor. Die Bilder pro Sekunde können sinken.",
         "Le cose, al doppio; la gente, come prima. Le immagini al secondo possono calare.",
         "As coisas, ao dobro; as pessoas, como na anterior. Os quadros por segundo podem cair."},
        {"Buttons on the screen", "Botones en pantalla", "Boutons à l'écran", "Tasten im Bild", "Pulsanti a schermo", "Botões na tela"},
        {"How the game shows which one to press.", "Cómo te dice el juego cuál pulsar.", "Comment le jeu montre lequel appuyer.", "Wie das Spiel zeigt, welche zu drücken ist.",
         "Come il gioco mostra quale premere.", "Como o jogo mostra qual apertar."},
        {"Your keys, or the console's buttons while you play with a pad.", "Tus teclas, o los botones de la consola mientras juegas con mando.",
         "Vos touches, ou les boutons de la console quand vous jouez à la manette.", "Deine Tasten, oder die der Konsole, solange du mit einem Controller spielst.",
         "I tuoi tasti, o i pulsanti della console mentre giochi con il controller.", "Suas teclas, ou os botões do console enquanto você joga com controle."},
        {"Keys", "Teclas", "Touches", "Tastatur", "Tasti", "Teclas"},
        {"Those in use", "Los que uses", "Ceux utilisés", "Die benutzten", "Quelli in uso", "Os que você usa"},
        {"Brightness", "Brillo", "Luminosité", "Helligkeit", "Luminosità", "Brilho"},
        {"Makes the picture lighter or darker.", "Aclara u oscurece la imagen.", "Éclaircit ou assombrit l'image.", "Macht das Bild heller oder dunkler.",
         "Schiarisce o scurisce l'immagine.", "Clareia ou escurece a imagem."},
        {"Volume", "Volumen", "Volume", "Lautstärke", "Volume", "Volume"},
        {"F9 turns the sound off and on again.", "F9 lo quita y lo devuelve.", "F9 coupe le son et le remet.", "F9 schaltet den Ton aus und wieder ein.",
         "F9 toglie l'audio e lo rimette.", "F9 desliga o som e o liga de novo."},
        {"Silence", "Silencio", "Muet", "Stumm", "Muto", "Mudo"},
        {"Mouse speed", "Velocidad del ratón", "Vitesse de la souris", "Mausgeschwindigkeit", "Velocità del mouse", "Velocidade do mouse"},
        {"How far the mouse turns the camera (keys + and -).", "Lo que gira la cámara con el ratón (teclas + y -).",
         "De combien la souris tourne la caméra (touches + et -).", "Wie weit die Maus die Kamera dreht (Tasten + und -).",
         "Quanto il mouse gira la telecamera (tasti + e -).", "Quanto o mouse gira a câmera (teclas + e -)."},
        {"Invert the mouse up and down", "Invertir el ratón en vertical", "Inverser la souris (vertical)", "Maus vertikal umkehren", "Inverti il mouse in verticale",
         "Inverter o mouse na vertical"},
        {"Moving the mouse up lowers the view.", "Mover el ratón hacia arriba baja la vista.", "Monter la souris baisse la vue.",
         "Die Maus nach oben senkt den Blick.", "Muovere il mouse in su abbassa la vista.", "Mover o mouse para cima baixa a visão."},
        {"Frame counter", "Contador de imágenes", "Compteur d'images", "Bildzähler", "Contatore di immagini", "Contador de quadros"},
        {"The real pictures per second, at the top left (F2).", "Las imágenes por segundo reales, arriba a la izquierda (F2).",
         "Les vraies images par seconde, en haut à gauche (F2).", "Die echten Bilder pro Sekunde, oben links (F2).",
         "Le vere immagini al secondo, in alto a sinistra (F2).", "Os quadros por segundo reais, no alto à esquerda (F2)."},
        {"No", "No", "Non", "Nein", "No", "Não"},
        {"Yes", "Sí", "Oui", "Ja", "Sì", "Sim"},
        {"Keyboard and mouse...", "Teclado y ratón...", "Clavier et souris...", "Tastatur und Maus...", "Tastiera e mouse...", "Teclado e mouse..."},
        {"Which key does what: every one can be changed.", "Qué tecla hace cada cosa: todas se pueden cambiar.", "Quelle touche fait quoi : toutes se changent.",
         "Welche Taste was tut: Jede lässt sich ändern.", "Quale tasto fa cosa: si possono cambiare tutti.", "Qual tecla faz o quê: todas podem ser mudadas."},
        {"Recommended values", "Valores recomendados", "Valeurs conseillées", "Empfohlene Werte", "Valori consigliati", "Valores recomendados"},
        {"What works best on this computer.", "Lo que mejor va en este equipo.", "Ce qui marche le mieux sur cet ordinateur.", "Was auf diesem Computer am besten läuft.",
         "Ciò che va meglio su questo computer.", "O que funciona melhor neste computador."},
        {"Return to the game", "Volver al juego", "Retour au jeu", "Zurück zum Spiel", "Torna al gioco", "Voltar ao jogo"},
        {"The changes are already saved.", "Los cambios ya están guardados.", "Les changements sont déjà enregistrés.", "Die Änderungen sind schon gespeichert.",
         "Le modifiche sono già salvate.", "As mudanças já estão salvas."},
        {"↑ ↓ choose     ← → change     mouse: click and wheel     Esc back", "↑ ↓ elegir     ← → cambiar     ratón: clic y rueda     Esc volver",
         "↑ ↓ choisir     ← → changer     souris : clic et molette     Échap retour", "↑ ↓ wählen     ← → ändern     Maus: Klick und Rad     Esc zurück",
         "↑ ↓ scegli     ← → cambia     mouse: clic e rotella     Esc indietro", "↑ ↓ escolher     ← → mudar     mouse: clique e roda     Esc voltar"},
        {"The game cannot be saved during a mission.", "No se puede guardar durante una misión.", "On ne peut pas sauvegarder pendant une mission.",
         "Während einer Mission kann man nicht speichern.", "Non si può salvare durante una missione.", "Não dá para salvar durante uma missão."},
        {"QUIT", "SALIR", "QUITTER", "BEENDEN", "ESCI", "SAIR"}, // in the pause menu of the game, with its letters
        {"Close the game", "Cerrar el juego", "Quitter le jeu", "Spiel beenden", "Chiudi il gioco", "Fechar o jogo"},
        {"Back to Windows at once: what you have not saved is lost.", "Vuelve a Windows al momento: se pierde lo que no hayas guardado.",
         "Retour immédiat à Windows : ce qui n'est pas sauvegardé est perdu.", "Sofort zurück zu Windows: Nicht Gespeichertes geht verloren.",
         "Torna subito a Windows: ciò che non hai salvato va perso.", "Volta ao Windows na hora: o que você não salvou se perde."},
        {"F12:  close the game", "F12:  cerrar el juego", "F12 :  quitter le jeu", "F12:  Spiel beenden", "F12:  chiudi il gioco", "F12:  fechar o jogo"},
        {"close the game", "cerrar el juego", "quitter le jeu", "Spiel beenden", "chiudi il gioco", "fechar o jogo"},
        {"Tab:  picture, mouse and sound settings", "Tab:  ajustes de imagen, ratón y sonido", "Tab :  réglages de l'image, de la souris et du son",
         "Tab:  Einstellungen für Bild, Maus und Ton", "Tab:  impostazioni di immagine, mouse e audio", "Tab:  ajustes de imagem, mouse e som"},
        {"Real FPS: %.0f    Game speed: %.0f%%    F4: keys    F10: settings", "FPS reales: %.0f    Velocidad del juego: %.0f%%    F4: teclas    F10: ajustes",
         "FPS réels : %.0f    Vitesse du jeu : %.0f%%    F4 : touches    F10 : réglages", "Echte FPS: %.0f    Spieltempo: %.0f%%    F4: Tasten    F10: Einstellungen",
         "FPS reali: %.0f    Velocità del gioco: %.0f%%    F4: tasti    F10: impostazioni", "FPS reais: %.0f    Velocidade do jogo: %.0f%%    F4: teclas    F10: ajustes"},

        // the page of the keys
        {"Keyboard and mouse", "Teclado y ratón", "Clavier et souris", "Tastatur und Maus", "Tastiera e mouse", "Teclado e mouse"},
        {"Keyboard and mouse (F4 hides this)", "Teclado y ratón (F4 para ocultar)", "Clavier et souris (F4 pour cacher)", "Tastatur und Maus (F4 blendet aus)",
         "Tastiera e mouse (F4 per nascondere)", "Teclado e mouse (F4 para esconder)"},
        {"Press a key, a mouse button or the wheel...", "Pulsa una tecla, un botón del ratón o la rueda...", "Appuyez sur une touche, un bouton de souris ou la molette...",
         "Taste oder Maustaste drücken oder am Rad drehen...", "Premi un tasto, un pulsante del mouse o la rotella...", "Aperte uma tecla, um botão do mouse ou a roda..."},
        {"↑ ↓ ← → choose     Enter or click: change     Del: remove     Esc: back", "↑ ↓ ← → elegir     Intro o clic: cambiar     Supr: quitar     Esc: volver",
         "↑ ↓ ← → choisir     Entrée ou clic : changer     Suppr : enlever     Échap : retour", "↑ ↓ ← → wählen     Eingabe oder Klick: ändern     Entf: entfernen     Esc: zurück",
         "↑ ↓ ← → scegli     Invio o clic: cambia     Canc: togli     Esc: indietro", "↑ ↓ ← → escolher     Enter ou clique: mudar     Del: remover     Esc: voltar"},
        {"Usual keys", "Teclas de fábrica", "Touches d'origine", "Übliche Tasten", "Tasti originali", "Teclas de fábrica"},
        {"Back to the settings", "Volver a los ajustes", "Retour aux réglages", "Zurück zu den Einstellungen", "Torna alle impostazioni", "Voltar aos ajustes"},
        {"Walk forward", "Caminar hacia delante", "Avancer", "Vorwärts gehen", "Cammina avanti", "Andar para a frente"},
        {"Walk backward", "Caminar hacia atrás", "Reculer", "Rückwärts gehen", "Cammina indietro", "Andar para trás"},
        {"Walk left", "Caminar a la izquierda", "Aller à gauche", "Nach links gehen", "Cammina a sinistra", "Andar para a esquerda"},
        {"Walk right", "Caminar a la derecha", "Aller à droite", "Nach rechts gehen", "Cammina a destra", "Andar para a direita"},
        {"Walk slowly", "Caminar despacio", "Marcher lentement", "Langsam gehen", "Cammina piano", "Andar devagar"},
        {"X: run, greet, accept", "X: correr, saludar, aceptar", "X : courir, saluer, accepter", "X: rennen, grüßen, annehmen", "X: correre, salutare, accettare",
         "X: correr, cumprimentar, aceitar"},
        {"Square: hit, brake", "Cuadrado: golpear, frenar", "Carré : frapper, freiner", "Quadrat: schlagen, bremsen", "Quadrato: colpire, frenare",
         "Quadrado: bater, frear"},
        {"Triangle: use, grab, back", "Triángulo: usar, agarrar, atrás", "Triangle : utiliser, saisir, retour", "Dreieck: benutzen, greifen, zurück",
         "Triangolo: usare, afferrare, indietro", "Triângulo: usar, agarrar, voltar"},
        {"Circle: jump, taunt", "Círculo: saltar, provocar", "Rond : sauter, provoquer", "Kreis: springen, provozieren", "Cerchio: saltare, provocare",
         "Círculo: pular, provocar"},
        {"L1: target", "L1: fijar objetivo", "L1 : viser", "L1: Ziel erfassen", "L1: prendere di mira", "L1: mirar"},
        {"R1: shoot, throw", "R1: disparar, lanzar", "R1 : tirer, lancer", "R1: schießen, werfen", "R1: sparare, lanciare", "R1: atirar, arremessar"},
        {"L2: previous weapon", "L2: arma anterior", "L2 : arme précédente", "L2: vorige Waffe", "L2: arma precedente", "L2: arma anterior"},
        {"R2: next weapon", "R2: arma siguiente", "R2 : arme suivante", "R2: nächste Waffe", "R2: arma successiva", "R2: próxima arma"},
        {"L3: look back", "L3: mirar atrás", "L3 : regarder derrière", "L3: zurückschauen", "L3: guardare indietro", "L3: olhar para trás"},
        {"R3: crouch", "R3: agacharse", "R3 : s'accroupir", "R3: ducken", "R3: accovacciarsi", "R3: agachar"},
        {"Start: pause", "Start: pausa", "Start : pause", "Start: Pause", "Start: pausa", "Start: pausa"},
        {"Select: tasks; settings in the pause", "Select: tareas; ajustes en la pausa", "Select : tâches ; réglages en pause", "Select: Aufgaben; Einstellungen in der Pause",
         "Select: compiti; impostazioni in pausa", "Select: tarefas; ajustes na pausa"},
        {"D-pad up", "Cruceta arriba", "Croix haut", "Steuerkreuz oben", "Croce su", "Direcional para cima"},
        {"D-pad down", "Cruceta abajo", "Croix bas", "Steuerkreuz unten", "Croce giù", "Direcional para baixo"},
        {"D-pad left", "Cruceta izquierda", "Croix gauche", "Steuerkreuz links", "Croce sinistra", "Direcional para a esquerda"},
        {"D-pad right", "Cruceta derecha", "Croix droite", "Steuerkreuz rechts", "Croce destra", "Direcional para a direita"},

        // the help
        {"Mouse", "Ratón", "Souris", "Maus", "Mouse", "Mouse"},
        {"camera", "cámara", "caméra", "Kamera", "telecamera", "câmera"},
        {"settings", "ajustes", "réglages", "Einstellungen", "impostazioni", "ajustes"},
        {"frame counter", "contador de imágenes", "compteur d'images", "Bildzähler", "contatore di immagini", "contador de quadros"},
        {"pictures per second", "imágenes por segundo", "images par seconde", "Bilder pro Sekunde", "immagini al secondo", "quadros por segundo"},
        {"motion blur", "desenfoque de movimiento", "flou de mouvement", "Bewegungsunschärfe", "sfocatura di movimento", "desfoque de movimento"},
        {"next antialiasing", "siguiente antialiasing", "anticrénelage suivant", "nächste Kantenglättung", "antialiasing successivo", "próximo antialiasing"},
        {"distance blur", "desenfoque de lejanía", "flou au loin", "Unschärfe in der Ferne", "sfocatura in lontananza", "desfoque ao longe"},
        {"sound", "sonido", "son", "Ton", "audio", "som"},
        {"full screen or window", "pantalla completa o ventana", "plein écran ou fenêtre", "Vollbild oder Fenster", "schermo intero o finestra", "tela cheia ou janela"},
        {"mouse speed", "velocidad del ratón", "vitesse de la souris", "Mausgeschwindigkeit", "velocità del mouse", "velocidade do mouse"},

        // the keys that have no letter
        {"Space", "Espacio", "Espace", "Leertaste", "Spazio", "Espaço"},
        {"Escape", "Escape", "Échap", "Esc", "Esc", "Esc"},
        {"Enter", "Intro", "Entrée", "Eingabe", "Invio", "Enter"},
        {"Tab", "Tabulador", "Tab", "Tab", "Tab", "Tab"},
        {"Backspace", "Retroceso", "Retour arrière", "Rücktaste", "Backspace", "Backspace"},
        {"Insert", "Insertar", "Inser", "Einfg", "Ins", "Insert"},
        {"Delete", "Suprimir", "Suppr", "Entf", "Canc", "Delete"},
        {"Page Up", "Re Pág", "Page préc.", "Bild auf", "Pag su", "Page Up"},
        {"Page Down", "Av Pág", "Page suiv.", "Bild ab", "Pag giù", "Page Down"},
        {"Home", "Inicio", "Début", "Pos1", "Inizio", "Home"},
        {"End", "Fin", "Fin", "Ende", "Fine", "End"},
        {"Caps Lock", "Bloq Mayús", "Verr. maj.", "Feststelltaste", "Bloc Maiusc", "Caps Lock"},
        {"Scroll Lock", "Bloq Despl", "Arrêt défil.", "Rollen", "Bloc Scorr", "Scroll Lock"},
        {"Num Lock", "Bloq Num", "Verr. num.", "Num", "Bloc Num", "Num Lock"},
        {"Print Screen", "Impr Pant", "Impr. écran", "Druck", "Stamp", "Print Screen"},
        {"Pause", "Pausa", "Pause", "Pause", "Pausa", "Pause"},
        {"Num Enter", "Num Intro", "Num Entrée", "Num Eingabe", "Num Invio", "Num Enter"},
        {"Left Shift", "Mayús izq.", "Maj gauche", "Umschalt links", "Maiusc sin.", "Shift esq."},
        {"Left Ctrl", "Ctrl izq.", "Ctrl gauche", "Strg links", "Ctrl sin.", "Ctrl esq."},
        {"Left Alt", "Alt izq.", "Alt gauche", "Alt links", "Alt sin.", "Alt esq."},
        {"Left Windows", "Windows izq.", "Windows gauche", "Windows links", "Windows sin.", "Windows esq."},
        {"Right Shift", "Mayús der.", "Maj droite", "Umschalt rechts", "Maiusc des.", "Shift dir."},
        {"Right Ctrl", "Ctrl der.", "Ctrl droite", "Strg rechts", "Ctrl des.", "Ctrl dir."},
        {"Right Alt", "Alt der.", "Alt droite", "Alt rechts", "Alt des.", "Alt dir."},
        {"Right Windows", "Windows der.", "Windows droite", "Windows rechts", "Windows des.", "Windows dir."},
        {"Menu", "Menú", "Menu", "Menü", "Menu", "Menu"},
        {"Left click", "Clic izquierdo", "Clic gauche", "Linksklick", "Clic sinistro", "Clique esquerdo"},
        {"Right click", "Clic derecho", "Clic droit", "Rechtsklick", "Clic destro", "Clique direito"},
        {"Middle click", "Clic central", "Clic milieu", "Mittelklick", "Clic centrale", "Clique do meio"},
        {"Side button 1", "Botón lateral 1", "Bouton latéral 1", "Seitentaste 1", "Pulsante laterale 1", "Botão lateral 1"},
        {"Side button 2", "Botón lateral 2", "Bouton latéral 2", "Seitentaste 2", "Pulsante laterale 2", "Botão lateral 2"},
        {"Mouse button 6", "Botón 6 del ratón", "Bouton 6 de souris", "Maustaste 6", "Pulsante mouse 6", "Botão 6 do mouse"},
        {"Mouse button 7", "Botón 7 del ratón", "Bouton 7 de souris", "Maustaste 7", "Pulsante mouse 7", "Botão 7 do mouse"},
        {"Wheel up", "Rueda arriba", "Molette haut", "Rad nach oben", "Rotella su", "Roda para cima"},
        {"Wheel down", "Rueda abajo", "Molette bas", "Rad nach unten", "Rotella giù", "Roda para baixo"},
    };

    inline constexpr const Phrase *phraseOf(std::string_view english)
    {
        for (const Phrase &phrase : kPhrases)
        {
            if (english == phrase[0])
                return &phrase;
        }
        return nullptr;
    }

    // The text itself when it is the same in every language.
    inline constexpr const char *translated(const char *english, Language language)
    {
        const Phrase *phrase = phraseOf(english);
        return phrase != nullptr ? (*phrase)[static_cast<size_t>(language)] : english;
    }

    // Of the languages that there are, that of a Windows language identifier; English for the rest.
    inline constexpr Language languageOfWindows(uint16_t identifier)
    {
        switch (identifier & 0x3FFu)
        {
        case 0x0Au: // Catalan, Basque and Galician readers get along better in Spanish than in English
        case 0x03u:
        case 0x2Du:
        case 0x56u:
            return Language::Spanish;
        case 0x0Cu:
            return Language::French;
        case 0x07u:
            return Language::German;
        case 0x10u:
            return Language::Italian;
        case 0x16u:
            return Language::Portuguese;
        default:
            return Language::English;
        }
    }

    // The language of a value of the settings: 0 is that of Windows, and from 1 on they go in the order of Language.
    inline constexpr Language languageOf(int setting, Language ofWindows)
    {
        return setting >= 1 && setting <= static_cast<int>(kLanguages) ? static_cast<Language>(setting - 1) : ofWindows;
    }
}

#endif // PS2_HOST_TEXTS_H
