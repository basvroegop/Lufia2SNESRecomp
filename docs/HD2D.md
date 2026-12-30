# HD-2D

With the OpenGL renderer, Battle, the world map and towns and dungeons are
presented as small dioramas in the manner of HD-2D games, built entirely from
the original graphics. Each kind of scene has its own switch in `config.ini`, on by
default, and a key that flips it while playing:

| Setting | Key | Scene |
|---|---|---|
| `HD2DBattle` | `F6` | Battle |
| `HD2DWorldMap` | `F7` | the world map on foot |
| `HD2DMaps` | `F8` | towns and dungeons |
| all three | `F5` | everything at once: HD-2D or the plain game |

`LUFIA2_HD2D=0` or `1` overrides all three for one run. Every other scene, and
every other renderer, shows the picture it always did. The scenes do not
depend on `Widescreen`: in 4:3 they are drawn to the original width.

A scene is drawn from one frame of the game. Frame interpolation leaves such a
frame alone, and when the display runs faster than the game the same scene is
presented again. The save-state menu shows the scene it was opened over; the
rewind film strip shows the frames rewind keeps, which are the authentic ones.
With the Japanese release, which has a program of its own, HD-2D stays off.

## Battle

The software PPU still draws the authentic frame. While the Battle scene owns
the screen it also exports BG1, BG2, BG3 and OBJ in isolation through the
runner's host-overlay extraction, and `src/lufia2_hd2d_scene.c` splits them
into three pictures: the background, the *actors* (party sprites, and the
enemies on whichever of OBJ or BG2 the battle currently draws them), and the
*interface* -- whatever the authentic frame shows beyond those two, solved per
pixel against the scanline's colour-math state so that translucent panels stay
translucent. Laid back over the world picture, the interface reproduces the
authentic frame exactly.

Three things are then moved or removed on purpose. While commands are chosen,
each party member is drawn inside its status card; that sprite is a portrait,
so it goes to the interface, and only fighters standing out on the floor are
treated as actors. A battle comes up with the party standing
where those cards are about to be drawn, for the few frames before the game
draws them; until its first panel shows, the party is left out. And the status
bar of the action phase is reduced to its cards: the dark plate and black
rules around them are dissolved so each card stands cut out over the scene.

`src/lufia2_hd2d_gl.c` then stages the world as a room. A reference camera is
placed so that a backdrop plane and a floor plane, textured by projecting the
background through it, look exactly like the SNES picture; each actor is a
billboard standing where its feet meet the floor. Something small (twelve
pixels high or less, such as an effect or a piece of a character) has no
feet of its own to go by and takes the footing of the nearest larger
figure; on a field, where the game's actor table says whose sprites are
whose, a small actor of its own (a lizard, an arrow in flight) stands on its
own feet instead, and a piece of an actor only takes the footing of that
actor's own body. From there the scene gets
what a flat frame cannot have: depth of field that leaves the fighters sharp, a
pool of light around the fight, bloom, light shafts and dust, a mirror image
on a polished floor, and a camera that pushes in when the battle
opens and then only breathes. Its lens is shifted and lengthened with every
move so the nearest row of fighters never leaves its place, which keeps the
interface -- drawn last, flat and unfiltered -- aligned with them. The scene
fills the whole window; outside the 4:3 picture the room simply continues.
With `Widescreen = 1` that is also how Battle gets its width: the PPU draws
the native picture, and the margin compositor and the moved HUD cards stand
down while HD-2D is on.

The presenter is not modified. `src/lufia2_hd2d_present.c` wraps the shader
preset hook it already calls with its context current, draws Battle frames
itself and passes all others to the configured preset.

How a background is staged -- where its backdrop meets its floor, the colour
of its haze and shafts, how glossy its floor is -- comes from a small table in
`lufia2_hd2d_gl.c`, keyed on the battle background id.

## World map

The world map needs no reading as a room: it already is a ground plane, the
Mode 7 plane the game looks straight down on. The camera is tilted back from
that view about the spot the party stands on, so the land runs off into haze
and soft focus, cloud shadows drift over it, and whatever the game draws as a
sprite stands up on the ground. The map is in this view
from its first frame; nothing eases into it.

A tilted camera sees far past the 1024-pixel ring of the world the PPU holds,
so the ground is drawn from the whole 4096-pixel world that
`patches/lufia2_intro_mode7_world.c` already rebuilds for the intro, checked
against the ring every frame; a frame it cannot explain falls back to the ring.
Characters and palette are resolved to colour on the GPU whenever the game
changes them, which is how the sea keeps moving.

Mountains, forests, villages, towers and castles stand up from that ground;
the stairs down to a cave, the one figure that is an opening in the ground
and not a thing on it, is named in the renderer and lies flat.
The game draws them as it draws its sprites, seen from the south, one row of
figures to a row of 16-pixel blocks; lying on a tilted plane they come out
squashed. So each row of blocks stands as a card that leans back from its
southern edge with its own picture on its face, at the slope where the camera
sees the picture as tall as it was drawn. The land or the row behind
disappears below its crest, the party walks behind it, and it throws a shadow
on the ground beside it. Nothing is modelled and no table of tiles is kept:

- what kind of terrain a block is comes from the game's own block table (the
  fifth byte of a block: land, sand, forest, sea, mountain). Sea lies flat,
  and so does land with sea on both sides of it, which is a bridge;
- which pixels of a block are the figure and which the ground around it comes
  from the colours: a colour that land, sand or sea is drawn in to any extent
  is ground;
- a figure taller than one block (a tower, a castle, a great snow peak) is
  recognised by its picture running on across the block's northern edge, and
  its card runs on with it.

That terrain is only known for the rebuilt world, so a frame that falls back
to the ring is flat.

Only the plain walking view is taken over. A frame in which the game turns or
tilts the plane itself, or splits the screen for a text window, keeps its
existing presentation, HD Mode 7 included.

## Sprites

Sprites are shown as the game draws them, in every scene. Nothing is taken
out of them and no shadow is thrown for them: most carry a shadow of their
own, drawn under their feet.

## Towns and dungeons

A town or a dungeon keeps the game's own point of view, unless somebody has
drawn what stands on its map: see [Standing objects](#standing-objects). The
picture is the original one, pixel for pixel, and nothing in it moves against
anything else; what it gains is light. Scenery throws shadows and sits in
shade at its foot, clouds drift over a town, a room or a cave is lit where
the party stands and dark beyond its walls, and the top and bottom of the
picture fall softly out of focus. The view is there from a map's first frame.

For the light the map needs heights, which is the one thing the game does not
store, so every pixel of the map's two tile layers is given one: it shows a
point that many rows above the ground, and as many rows south of where it is
drawn, because these maps draw a step back and a step up alike as one row of
the screen. The heights are read from the game's own layering and collision,
not from a list of tiles. The game draws over its sprites exactly those parts
of the scenery one can walk behind, so each such overhang stands on something
further south:

- a body in the lower layer, down to ground one can walk on: a house under
  its ridge, a bridge's face under its rail. A building is taken for a box two
  storeys high, its walls rising from where they stand and its roof level on
  top;
- or the rest of the same thing on the upper layer: a trunk under a crown,
  the posts of a gate;
- or nothing, and then it belongs to what stands beside it, or stands on its
  own lower edge, or hangs over a way through. A long one, or a body many
  times taller than wide, is a wall seen from above and stays low.

What blocks the way but is drawn under the sprites is low: furniture,
barrels, crates. Forest, recognised as blocked ground the map is tiled with,
rises as a mass. On a map made of rooms everything outside the floor is wall,
as high as the sprites; the pieces the upper layer builds walls from are found
by where the map uses them. Where one can walk comes from the map's walls and
the game's attribute grid, flooded out from the party, and in a room from
everyone in it. Water is learnt by watching which tiles and palette rows the
game animates.

The PPU holds one screen of the map and no more, so beyond the screen the map
is drawn from the processed map the game keeps in bank `$7F`, by the rule the
game itself streams it with, room marks and wrap-around at the map's edges
included. On the screen proper the PPU's own tilemaps are used, which also
hold what the game places on the map at run time. A frame the map does not
explain, or one whose layers scroll apart or carry a raster effect, keeps the
flat picture.

Sprites are drawn from OAM by the scene builder rather than taken from the
PPU's picture, which ends where its screen does: a head above the top row and
feet below the bottom one are the same number in OAM, and the game's own
record of where each actor stands says which it is. Only the actors the game
drew that frame are asked -- its routine draws those inside a window one
screen high -- because an actor a screen further north in the same street
answers to the same row; between one at the top of that window and one at
its bottom, the order the routine draws them in decides. While the camera
scrolls, OAM may still be the routine's run of the frame before, so an actor
that lay in that frame's window counts too; otherwise one at the top edge
(its rows wrapped to the bottom) was drawn at the bottom for a frame. The game also leaves out
of OAM whoever stands beside its 256-pixel screen. The presentation writes
nothing to guest memory: with HD-2D on, work RAM is the same on every frame as
with it off. A hook on `$83:A295` only reads the window the game's sprite
routine tests against, and the host's widescreen rebuild of the field sprite
list (`src/lufia2_sprite_visibility.c`) runs as it does without HD-2D. An actor
that stands outside that window but inside the taller 3D picture is drawn by
the presentation itself: it runs the game's own sprite routine once more over a
copy of work RAM, with the window as large as the picture. It builds any
animation frame the game has not uploaded with the game's own queue routines,
into its private copy of video memory only. An actor the game drew itself, or
one whose characters clash with those OAM shows, is left to the game. Past
the screen only actors of the room that is shown are drawn. On its screen the
game puts whoever stands there, whatever room they are in, and the black
tiles of a room that is not shown cover them. A model of rooms has no such
tiles, so there an actor in a room that is not shown is left out wherever it
stands; only the party leader is kept, whom the game shows going out by the
door.
Whether a sprite is hidden behind the scenery is the game's own rule, pixel
for pixel: where the map draws a tile over it and nowhere else. Text windows,
the name of the place and whatever else the game writes on its third layer
stay flat on top.

The game names the next map the moment a door is touched and fades the old
one out before it loads anything, so the map in memory is trusted until the
loader is at work, not until the map number changes: the scene stays staged
through the fade. After a save state is loaded, the map it stands in counts as
loaded, so the first door after it is seen in time as well; before, the old
map was shown for a few frames with the next map's model.

## Standing objects

A map becomes a small stage, with a floor that runs back and houses, trees
and walls standing on it, once it is known which tiles together picture one
thing. The maps do not say, and guessing it from layering and collision came
out right for one house and wrong for the next. So it is drawn by hand, in
the [object editor](#object-editor), and kept as one small text file per map:
`assets/hd2d/map_XX.txt`, `XX` the map number in hex. The files hold tile
coordinates and names, no graphics. A map without a file keeps the flat
picture and its light. `map_03.txt`, Elcid, is there as an example.

```text
lufia2-hd2d-objects 1
map 03 48 50                 map number (hex), size in 16-pixel cells
object house Inn             kind, then a name for people
eave 6                       optional: its walls are six tiles high
eave 9 24-25                 optional: nine in these columns, a gable
row 50 22-35 u               tile row, runs of columns, layers: l lower,
row 58 22-29 l 30-31 b       u upper, b both; tiles are 8 pixels
foot 65 22-27                optional: the tiles it stands on
object water Canal
sink 4                       it lies four tile rows below the ground
row 48 48-59 l
```

Every tile of an object stands on a base row, and the bottom edge of that row
is its foot line, where its picture meets the ground:

1. the nearest tile marked `foot` at or below it in its column;
2. else the nearest such tile in the nearest column that has one, the left
   one when two are as near: a beam hangs where its posts stand;
3. else the lowest tile of the object in its column.

So an object with no `foot` line stands on its lowest tile in each column, and
a house whose wing comes forward stands on two lines, the wing in front.

What is drawn above the foot line stands upright, a row of picture for a row
of height. A building is not a wall as tall as its picture: above the eaves
the picture shows its roof, which goes back as much as up. `eave` says how
many tile rows of wall there are; what is drawn above them is roof. The roof
is one surface over the whole object, so that a house with a wing stays
whole: level at the eaves as far north as the object's last foot line, and
from there rising to the ridge. `eave` followed by columns gives those
columns a wall height of their own: the triangle under a roof whose ridge
runs north, a tower. The roof then lies level at that height in each column
until the slope behind it is higher, and between two columns the height runs
evenly from one to the other.

A front that stands has sides the map never drew. Where a wall ends, or steps
back to a part of the object that stands further north, the side that faces
the eye is filled in with the colours of the end of that front, run together
into a tone and put in the shade: darker on a side that faces west, because
these maps are lit from the south-east, and darker toward the ground. Under a
gable the side rises to the ridge. The wall just under the eaves is in a
little shade as well.

Not everything stands on the ground. The water of a canal lies lower than
the street, and the map shows that by drawing the quay wall from the street
down to the water. An object with `sink` is such a floor: it does not stand
but lies that many tile rows below the ground, and the ground is open above
it. What stands with its foot line on that floor, for at least half the
length of the line, stands down there: a quay wall goes straight down into
the pit, and so does the face of a bridge under its rail, with whatever of
them is drawn higher than the floor is deep coming out above the street.
What the upper layer draws on such a floor lies on it, unless it belongs to
an object that stands. The map draws the wall at the north end of a pit and
shows those at its west and east edge on; these are filled in from the wall
it does draw, the courses carried round the corner, in the shade. The ground
under what stands at the rim, a post at the end of a quay, is the quay
carried on.

Give the floor every tile it has, also where the map hides it. In Elcid the
canal runs behind the shop, under the ridge of its roof, and the lower layer
has grass there: those tiles are part of the canal in the sample, so that
the quay wall stands on the floor along its whole length. Where a wall on a
floor has the bank at its foot instead, it stands in a slot of its own and
shows no further down than the camera can look past the bank.

An object of the kind `dormer` stands on the object that is drawn just under
its foot line, at the height that object has there. A dormer on a roof so
stands upright where the roof slopes away behind it, and is closed to a box
with a cheek at either side and a lid. With `eave` it has a roof of its own
above that many rows of front. A chimney, or a post on a wall, is the same
kind.

The stage is seen from where the game looks: a point is drawn smaller the
further north it lies, about the row the party walks on, which keeps its
place on the screen. With the eye infinitely far away the
stage is the game's picture again, pixel for pixel, so nothing moves when a
map comes up. Sprites stand on the floor as the game draws them, and whether
one is hidden is still the game's own rule: where the map draws a tile over
it. `LUFIA2_HD2D_STAGE=<reach>,<lean>,<pitch>` tunes the view for one run:
the distance north, in pixels, at which things are half as large (620), how
much nearer a point counts for each pixel it stands above the ground (0.10),
and how much of a row of roof is height, the rest being depth (0.5).

The files are looked for in the folder `LUFIA2_HD2D_OBJECTS` names, else in
`assets/hd2d` beside the executable, and are read again when they change, so
a map can be drawn while the game shows it. Every release but the Japanese
one runs on the American program, and its maps are the American maps but for
a few tiles (the Dutch churches carry no cross), so one set of files serves
them all.

## Object editor

`tools/hd2d_editor` is a small local web page for drawing those files. It
needs Python 3 with Pillow, and a ROM, the American or the Dutch release, from
which it draws the maps in memory; the object files are the only thing it
writes.

```bash
python3 tools/hd2d_editor/server.py --rom lufia2.sfc --objects assets/hd2d
```

Then open `http://127.0.0.1:8777/` and pick a map. Its interface is in Dutch.
An object is a set of tiles in one colour; changes are saved as they are
made.

| Tool | Key | |
|---|---|---|
| Selecteer | `S` | choose the object under the pointer |
| Kwast, Rechthoek | `B`, `R` | add tiles to the chosen object; `N` starts a new one |
| Gum | `E` | take tiles away |
| Toverstaf | `W` | add everything joined to the tile clicked that is not bare ground |
| Laag | `L` | switch a tile between the upper layer, the lower one and both |
| Voet | `V` | mark the tiles an object stands on |
| Dakrand | `D` | drag to where the wall ends and the roof begins; with Shift held, draw that edge column by column, along the slopes of a gable |

An object has a kind, a name, and two numbers: Muurhoogte, the `eave` of the
file, and "Ligt verdiept", its `sink`. The kind is a label, but for two: a
new object of the kind Water/verdiepte vloer starts four tiles deep, and one
of the kind Dakkapel/schoorsteen stands on the object under it.

The brush takes a 16-pixel cell or a single tile (`T`). The Staand view (`2`)
colours only what will stand up, and shows a floor that lies lower in blue;
it is the quickest check that no ground was caught in an object. Over
sprites (`P`) hatches the tiles the game draws over its sprites and
Geblokkeerd (`K`) where one cannot walk. "Zoek gelijke" copies an object to
every other place on the map with the same picture, and "Zoek op alle
kaarten" to every other map.

## Towns in 3D

A town can also be shown as a real 3D model instead of the game's picture.
The model is built outside the game from the map and its object file (the
builder is not in this repository yet). There are two kinds of file, `XX` being
the map number in hexadecimal:

- `assets/hd2d/map_XX.l2m`, the model that comes with the game. It holds the
  mesh and, for each tile of its textures, a recipe: which tile of the map
  goes there and which of its pixels. It holds none of the game's graphics
  and only few of its tile numbers (where a tile stands that the map itself
  does not have in that place). The game follows the recipes with the player's
  own ROM (`src/lufia2_hd2d_model.c`, where the format is described), on the
  thread that prepares scenes ahead; it takes well under a fifth of a second.
- `map_XX.l2t3`, a scene: what the builder writes and what comes out of a
  model, with the map's tiles as textures. It is ROM-derived and never goes
  into the repository. While working on a map, the scenes in the folder
  `LUFIA2_HD2D_TOWN3D` names go before the models.

`tools/hd2d_town/pack_town.py <rom> <map_XX.l2t3> <map_XX.l2m>` turns a scene
into a model, from which the game gets the same scene byte for byte.

A model belongs to one layout of its map. The US and the Dutch ROM
share it; the other languages have not been tried. When a changed ROM has the map laid out another way, the game says
so on stderr and shows that map without 3D; new graphics or colours on the same
layout simply show up in the model. A map without a file keeps the look
described above. The file is read again when it changes.

A map of rooms, such as the houses of a town, can have a model too. Only the
room the party is in is drawn: the game marks every other room's cells as
hidden, and whatever part of the model shows a hidden cell's picture is left
out, so the rest stays black as in the original. Indoors there is no sun,
haze or sun shadow. Daylight falls in through the drawn windows (the light
blue of their glass on a wall that faces into the room), with lighter patches
on the floor before them, and a fire gives a warm, slightly flickering light
only where the picture shows it burning. Every burning thing the map draws
counts: a hearth, a brazier, a candlestick, a torch on a wall. The model
lists them (chunk `FIR1`, a picture box each, written by the builder from
its extras), and the game lights each box as a fire of its own from the
flame pixels in it (`Lufia2Hd2dTownLights` in `src/lufia2_hd2d_town.c`).
Windows the game still finds by itself, from the pane colour.
Out of doors the model may go on past the map's edges, as far as the
widescreen room data (`assets/widescreen/lufia2.l2rooms`) extends the map
in 2D: the builder copies the model cell by cell from the cells that data
names, so a wide view at the edge of a town shows more town, not the plain
land beyond. Such a model ends with a chunk `BND1` (cells past the west,
east, north and south edges), and the plain land beyond, a little below
the ground, starts past it, so it does not cover a canal running on.
The game animates fire and water by rewriting the pictures and colours
behind its tiles, not the tiles themselves. Each frame the model's tiles
in view whose characters or used colours changed since the last frame are
drawn anew, row runs at a time, from what the model was built from; when
the animation comes back round to the frame the model was built in, the
picture is again exactly as built.
When a tile's layer goes empty all over (a bush cut away, a pot lifted,
a pillar pushed on), the sides and back the builder made up for what
stood there go empty too, so nothing of it is left standing. What the game puts later on floor
that was bare when the scene was built (a pillar pushed to a new place)
shows there flat, as the map draws it, also on floor whose drawn shadow
was relit; and when a tile's words change, the sun's shadow map and the
room's maps are made again, so no shadow stays where the thing stood.
Furniture the party walks over, such as a stool, is marked in the model
(`LUFIA2_HD2D_TOWN_WALK` added to its kind). It is drawn after the rest of
the room and leaves no depth behind, so a sprite on it stays whole, as the
game draws the party over a stool, while the low front rim still hides the
feet behind it.
A raised floor, such as the chancel of a church, can carry sprites: the
builder writes its boxes (map columns, picture rows, height) in a `STD1`
block after `TIL1`, and a sprite whose feet end in such a box stands that
much higher. It is moved up and back by the same amount, along the game's
line of sight, so seen as the game sees it nothing changes; its shadows go
with it. A box may also be lower than the ground, such as the floor of a
pit in a cave, see [Sprites in a town built in 3D](#sprites-in-a-town-built-in-3d).
A room is lit by a key light, high from the front left (225 degrees, 60
up), where the town's sun stands and where the maps draw their shadow tiles
indoors: a band along the front wall and the left wall, behind a counter,
under a bench. The builder replaces those tiles by their lit twins and
writes the front wall the view cuts away, at its full height, as boxes that
only throw shadow (a `CST1` block after `STD1`, vertices like the scene's;
older games stop reading before it). Each time the room shown changes, a
depth map of that room alone, with those boxes, is made from the key light;
the furniture and the sprites throw their shadows in it as well. Light from
all over gives 0.40 and the key light 0.70, so the shade is clear but not
black; the windows no longer lay a patch of daylight on the floor, which
filled that shade in. `LUFIA2_HD2D_ROOM_KEY=strength,azimuth,height` tries
other settings.
An open door is a light of its own. The builder writes each doorway (`door`
in the extras) as a `DOR1` block after `CST1`: per door the opening's x0 and
x1, the z of its outer end and how deep it is. It also puts a shadow box over
the doorway, so the key light no longer falls in slanting through the gap.
The game takes the doors of the room shown (up to four) and lets daylight in
as a cone: the doorway lit in full, widening 30 degrees to each side into
the room and dying out over 56 pixels, up to 28 pixels high. That breaks the
shade along the front wall the same on both sides of the door.
`LUFIA2_HD2D_ROOM_DOOR=strength,spread,reach,height` tries other settings.
A room's low front rim is marked as well (64 added to its kind). In the
game's picture the party walks on the row behind the beam, and the beam and
the black row under it, the foot of the front wall drawn on the upper layer,
cover it but for the top of its head. In the model the rim stands a few
pixels behind the party's feet, so the town shader draws a marked face nearer
the eye, every point along its own ray (12 pixels where the party stands):
on the screen nothing moves, but in depth the rim lies before the party.
Under each column of a front rim the builder puts a face over the rows the
game draws all black (kind 11), which the town shader fills with the
backdrop colour, blurred as a face there would be. Its top is the rim's foot
(the z the builder stores in its normal's y; x and z there give a pixel of
the rim, for hiding it with the rim's room), drawn nearer the eye in the
same way, so rim and void meet without a seam and the void leans back but
stays before the party's row. A sprite behind the rim is hidden under it to
the shoulders, as in the game. The void throws no shadow and is left out of
the depth passes. A doorway's floor is not black, so nobody going out is
hidden. Every front rim gets mark and void, whether it is drawn on the
upper layer (a house's beam) or on the lower one with the floor (the earthen
edge of a cave, the stone edge of a tower): the party walks under it, as in
the towns. Only a way out the party walks out over (marked `walk` in the
builder's extras) gets neither.
The black round the rooms is closed: the builder lays a level top at the
walls' height over it (kind 12), so that no view shows a wall's far side or
the next room past it. It always covers: where it is black, or its room is
not shown, the town shader draws it in the backdrop colour. Like the void it
is left out of the depth passes.
A wall between two rooms of a house is the back wall of the room in front
and the front wall of the room behind it, where every other room has a low
rim. It is marked too (`LUFIA2_HD2D_TOWN_BEHIND`, 32 added to its kind):
while the party leader's feet are behind it, the town shader cuts it down to
that low rim, so the party is not hidden behind a full wall; walking back it
rises again over a few pixels, and in its door it stands. No model uses it
for now: in the game's own picture such a wall shows in full, and so it does
in 3D.

The model is made from the map as the ROM holds it, so a door that opens or a
chest that is opened would stay as built. The file therefore also carries the
map it was made from: every tile's two tilemap words, and per tile which of
its pictures show that tile as drawn (`TIL1`, after the triangles; a game
that does not know it stops reading before it). Each frame the game compares
the tiles in its window with those (`src/lufia2_hd2d_scene.c`) and draws the
ones that differ anew into the model's pictures from what the PPU holds
(`PatchTown` in `src/lufia2_hd2d_gl.c`); once the map shows the built tile
again it goes back. A tile the builder relit or filled is left alone. Where the
scene keeps texels of a tile see-through in a given look (`CUT1`, after
`BND1`: per entry the tile's column and row, its lower and upper word, and a
bit per texel; such as the corners a lever stone's drawing paints round it,
for each position of the lever), a tile drawn anew with those words keeps
them see-through in what stands; the ground under it is drawn as always. More
than 64 changed tiles at once is the first frame of a map, with the PPU still
holding the one before, and is ignored. Someone standing in a door that
opened stands behind the face it is drawn in; they are brought nearer along
the camera's own rays, scaled about the eye, to just in front of it, so the
picture of them does not change and they do not climb the door's face as
they walk in. Their shadow stays where it is. (Moved along the game's line of
sight instead, as the `game` view still does, they would rise and grow before
the fade, seen from the tilted camera.)

The camera hangs above the party, tilted 40 degrees down, at the distance
that shows the game's own width at the party's row, and follows the game's
camera; nothing moves when a map comes up. Walls, roofs, trees, the canal and
its water stand in 3D; the sprites stand upright at their feet and are lit
where they stand. The shadow drawn under every character's feet is taken out
of the picture while playing (`src/lufia2_hd2d_shadow.c`: the darkest colour
of the sprite's palette, in the ellipse it forms below the feet, wherever it
outlines nothing; monsters and things keep theirs, told apart by the sprite
the game keeps per actor at `$05D2`), and each sprite casts its own shadow
from the sun instead, with a soft shade on the ground at its feet.

The sun stands where the shadows drawn into the maps say it does: south-west,
in front of the town and to the left (azimuth 225 degrees, 45 degrees high).
Its shadows fall to the right of things and run back from them, with a soft
shade where walls and trees meet the ground; fronts that face the viewer stay
lit. The shadows the artist drew are not in the town model: each is a darker
copy of a lit tile, and the model has the lit one in its place, so the sun's
shadows are the only ones (the dark under the forest stays). Distance fades
into a warm haze that glows gold towards the top of the picture, and a band
across the party stays sharp while above and below it falls out of focus. Bloom,
light shafts, the vignette and the colour grade are those of the other
scenes. Text windows are drawn over it as everywhere else.

Something carried or thrown (a pot over the head, an arrow) stands at the
feet of the one who holds it, not at its own lower edge, so it is drawn in
front of the carrier and not behind their head.

During the fade to black at a door the game overwrites its tile map row by
row before the screen goes blank. For those frames (at most 32, while the
screen is dimmed, with the same camera and load) the last frame the map
explained is kept on screen with the sprites and the brightness still
moving, so the town does not flash back to the flat picture.

`F5` switches all HD-2D on or off at once, so the 3D town and the plain game
can be compared while playing; `F8` alone does the same for towns.

| Variable | |
|---|---|
| `LUFIA2_HD2D_TOWN3D` | folder with `map_XX.l2t3` files, which go before the models in `assets/hd2d`; `0` shows no map in 3D |
| `LUFIA2_HD2D_TOWN3D_CAMERA` | `pitch,fov,zoom,upright`, default `40,30,1,1`: tilt and field of view in degrees, a zoom factor, and how upright the sprites stand (0 flat, 1 straight up) |
| `LUFIA2_HD2D_TOWN3D_SUN` | `azimuth,height` in degrees, default `225,45`: where the sun stands, read when the town is loaded |
| `LUFIA2_HD2D_ROOM_LIGHT` | `ambient,window,fire,reach,glow,glowreach`, default `0.8,0.3,0.3,44,0.5,48`: the light all over a room, how much more a window and a fire give, how far a fire reaches (map pixels), and how much and how far a window glows into the room |
| `LUFIA2_HD2D_TOWN3D_VIEW=game` | draw the model in the game's own oblique projection, to check it against the original picture |
| `LUFIA2_HD2D_TOWN3D_TILES` | set: report on stderr how many tiles are drawn anew (doors, chests) |

The scenes hold pictures from the ROM, so only the models are included here.

### Sprites in a town built in 3D

- A sprite stands on its feet and keeps its sides vertical on screen, also at
  the edges of the picture, where the perspective would make it lean.
- In a door that opened it is cut off at the lintel, and hidden once it is
  past the opening, where the game draws the wall over it (the priority bit
  of either layer). In a room, what the game draws the map over is left out
  too when the scene has that part of the map lying flat.
- In a sunk floor (a `STD1` box with a negative height) bodies stand down
  there, and on the wall above it (a ladder) as deep as they have climbed.
  What appears over the pit later, an arrow or a puff of dust, stays up.
- Things the party pushes about are listed in `UPR1` (tile column, row,
  width and height, four u16 each, after `CUT1`). The scene has nothing of
  them; the game finds their tiles wherever the map shows them and draws
  them as upright sprites with a shadow.
- Someone who jumps moves in the picture only. Off a ledge they go one cell on
  in the map, a pixel a frame, or across it, and their height is what that
  place and the picture row leave; so they stay before the ledge, and get
  smaller only as they fall. `LUFIA2_HD2D_JUMP_SLOTS` are read from WRAM.
- A dialogue balloon moves along with the speaker: the interface is shifted
  so that the end of the balloon's tail is beside them, within the picture.

### Going from map to map

Scenes are read and prepared on a thread of their own
(`src/lufia2_hd2d_town.c`). The game sets the number of the next map some
frames before it shows it; from then on the scene goes to the GPU in slices
of 6 MB a frame. The last two towns stay there, and depth textures are used
again. A scene that was not announced in time is loaded on the spot.
`LUFIA2_HD2D_PERF=<csv>` writes the times of each frame,
`LUFIA2_HD2D_PERF_FINISH=1` with the GPU's part, and `LUFIA2_DEV_PACED=1`
keeps a scripted run at the game's own speed, with sound.

## Development automation

`LUFIA2_DEV_SCRIPT=<file>` runs the game unattended: scripted pad input, WRAM
pokes, frame captures and a scripted exit, keyed on the guest frame counter.
The window stays hidden and takes no input unless `LUFIA2_DEV_SHOW=1`. The
command list is at the top of `src/lufia2_dev_script.h`; `shot` writes the
composed SNES frame, `hdshot` the HD-2D scene, `ppu` dumps the PPU's registers
and memory, and `layers` records a staged frame for `Lufia2Hd2dPreview`, which replays it through the renderer off
screen at any size:

```bash
cmake --build build/mac --target Lufia2Hd2dPreview
build/mac/Lufia2Hd2dPreview frame.l2hd out.png 1920 1080
```

A recorded world-map frame holds the whole world, so the preview can look at
any part of it: `LUFIA2_HD2D_AT=<x>,<y>` puts that plane pixel at the
picture's top left. For a town or a dungeon, `LUFIA2_HD2D_RELIEF=<out.png>`
writes the heights the light is worked out from as a picture: brighter is
higher, red is drawn over the sprites.
