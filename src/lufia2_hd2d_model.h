#ifndef LUFIA2_HD2D_MODEL_H
#define LUFIA2_HD2D_MODEL_H

#include <stddef.h>
#include <stdint.h>

/* 3D models of maps, without anything of the game in them.
 *
 * A scene (lufia2_hd2d_town.h) holds pictures and tile numbers of the game,
 * so it cannot be passed on. A model, `map_XX.l2m`, holds the mesh and, for
 * each tile of the scene's pictures, a recipe: which tile of the map goes
 * there and which of its pixels. With the player's own ROM it gives the very
 * scene it was made from. tools/hd2d_town/pack_town.py makes models. */

/* The running game's image, which must stay where it is. */
void Lufia2Hd2dModelSetRom(const uint8_t *rom, size_t size);

/* The scene (L2T3) of a model, for the caller to free; NULL when the model is
 * damaged, or the ROM's map is laid out another way than the model's. */
uint8_t *Lufia2Hd2dModelScene(const uint8_t *model, size_t size,
                              size_t *scene_size);

#endif
