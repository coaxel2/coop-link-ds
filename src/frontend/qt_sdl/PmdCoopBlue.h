// Pokémon Donjon Mystère : Équipe de Secours Bleue (DS, Europe, code APHP) : co-op.
//
//   * se voir : les autres joueurs sont dessinés là où ils sont, dans la base / le village (mode sol) et dans un donjon
//     (même donjon, même étage), avec LEUR espèce (capture OAM du héros de l'ami, envoyée quand l'image d'animation change),
//     leur nom au-dessus, qui marchent et se tournent ; seulement pendant le déplacement libre (ni menu ni dialogue en bas) ;
//   * avancer ensemble : la fonction du jeu qui fixe la pré-graine de la partie de donjon (SetDungeonRNGPreseed23Bit, dans
//     l'overlay du donjon) est remplacée par 5 mots ARM qui posent la graine de l'hôte ; la chaîne de GenerateDungeonRNGSeed
//     donne ensuite les mêmes étages 1, 2, 3...  Sans autre joueur, le code d'origine est remis : rien n'est imposé.
// Adresses et méthode : docs/pmd/bleue.md.

#ifndef PMDCOOPBLUE_H
#define PMDCOOPBLUE_H

#include "types.h"

namespace melonDS { class NDS; }

class PmdCoopBlue
{
public:
    static const melonDS::u8 kTag = 0xB7;       // trame du pont : [tag][rôle][taille u16][charge utile]

    static bool Active();                       // vrai tant que la cartouche APHP tourne
    static void FrameUpdate(melonDS::NDS* nds); // thread d'émulation, après chaque RunFrame
    static void SetRoom(int myRole, int peers); // rôle dans la salle (1 = hôte) et nombre de liens (0 = seul)

    static int BuildPacket(melonDS::u8* out, int max);      // max >= 600
    static void OnPacket(int role, const melonDS::u8* data, int len, const char* name);
    static bool TakeMessage(char* out, int max);

    // Thread d'interface : dessine les autres sur les copies 256x192 RGB32 (le monde est sur l'écran du bas).
    static void Draw(melonDS::u32* top, melonDS::u32* bottom);

    // Labo.
    static void DebugString(char* out, int max);
    static void LabSeed(melonDS::u32 seed);          // impose la graine (0 = arrêt)
    static void LabGhost(int dx, int dy);            // un ami fantôme (capture de notre héros) à (dx,dy) pixels de nous ; 0 0 = arrêt
};

#endif
