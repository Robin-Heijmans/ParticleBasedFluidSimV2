# Water references: rivers, lakes and seas (B-087)

Reference study for the river and lake/sea look (Robin, 2026-12-18): "The river and sea are good progress but can be
improved more". What good-looking water in games and in real life has, how they build it where that is known, how our
renderer compares, and which backlog item closes each gap. Written by the rendering agent; summaries are in our own
words, follow the links for the originals.

Where a studio never published its technique, the doc says "observed" (seen in footage or screenshots) instead of
guessing the implementation.

## 1. What our water does today (DemoGym river and lake, 2026-12-18)

Pipeline: particles -> 128^3 (or 96/64) density map (`RenderPrep.usf`) -> raymarch in a post-process pass
(`FluidMarch.usf`, Transparent shading model):
- Surface found by marching the density field, normal from the density gradient; up to `NumRefraction` surface
  bounces, choosing the brighter of reflect/refract per bounce (Lague's scheme).
- Colour = Beer-Lambert **absorption only** (Water: 0.45 / 0.06 / 0.02 per metre, Blue Water preset more). There is no
  in-scattering for water: the body itself never glows blue-green; its colour is the floor's light tinted by the path.
- Refraction: scene colour sampled along the bent ray (screen space).
- Reflection: Fresnel (IOR 1.33) times the **sky only** (on-screen sky pixels, else sky atmosphere / sky light). No
  reflection of nearby geometry, and indoors the reflection is still the sky.
- Sun: GGX highlight, roughness 0.07, not occluded by scene shadows.
- B-038 surface waves: 4 Gerstner components as a normal + parallax shift (render only), off by default.
- B-058 flow ripples: two advected noise layers along the half-res flow map, one scale (`FlowRippleSize`).
- B-057 wave maker (simulated, gpu-sim).

What the DemoGym shots show (`scratchpad\demogym2\DemoGym_montage.png`, `shots_f3\f3_7.png`, `f3_10.png`):
- **River**: reads as a long tank of dark teal glass. Uniform colour, no foam at the rocks or the weir, no visible
  flow detail from the camera distance, the end of the volume shows a flat vertical water face.
- **Lake**: pleasant turquoise over the light floor, gentle wave pattern, but flat and uniform: no shore band, no
  foam, no reflections of the jetty/rocks, no caustics on the floor, and the near edge is a vertical cut face of water
  ("aquarium" edge) where the volume box ends.
- **Basin/shower** (B-083/B-084): clear water on white porcelain/tiles almost invisible.

## 2. References

### 2.1 Realistic games

**Red Dead Redemption 2 (Rockstar, 2018)**
- Looks good because: rivers behave like rivers: speed changes with depth and in bends, so the surface texture
  changes along the river ([GamesRadar, video game geographer](https://gamesradar.com/games/open-world/red-dead-redemption-2-has-some-of-the-most-accurate-rivers-in-video-games-according-to-the-video-game-geographer-who-charted-skyrim-and-zeldas-waterways)).
  Screen-space reflections on rivers and lakes ([GamingBolt PC analysis](https://gamingbolt.com/red-dead-redemption-2-pc-tech-analysis-comparison-with-ps4-pro-and-more/amp)).
- Observed: turbid green-brown river water (sediment, not glass-clear), whitewater on rapids, foam streaks
  following the current, wet darkened banks and characters, interaction ripples from horses and wading.
- Technique: not published. Its water artist (David O'Reilly) later called Crimson Desert's particle-based river
  simulation a step beyond RDR2's ([GamingBolt](https://gamingbolt.com/?p=639864),
  [Notebookcheck](https://www.notebookcheck.net/Former-Rockstar-Games-artist-Crimson-Desert-s-water-physics-better-than-Red-Dead-Redemption-2-s.1257889.0.html)).
  Relevant to us: a live simulation like ours is what the experts now praise; the look layers on top decide the rest.

**GTA VI (Rockstar, trailers 2023-2026)**
- Reported: screen-space and ray-traced reflections on water
  ([Wccftech](https://wccftech.com/grand-theft-auto-vi-ray-tracing-global-illumination/),
  [Instant Gaming news](https://news.instant-gaming.com/en/articles/20326-ray-traced-reflections-are-a-thing-for-gta-vi-but-there-s-a-small-oversight));
  boats producing foam trails and splashes that react to the surface ([gamegpu comparison](https://en.gamegpu.com/news/igry/sravnenie-fiziki-vody-v-grand-theft-auto-vi-i-grand-theft-auto-v)).
- Observed in trailer footage: shallow coastal water that is glass-clear turquoise over sand and darkens to deep
  blue within metres, bright sun glitter, swash running up the beach and leaving darker wet sand, foam lines along the
  breaking edge, reflections of buildings and boats in marinas.
- Technique: not published. Treat as the target for "colour by depth + reflections + shore".

**The Witcher 3 (CD Projekt RED, 2015)**
- Its developers describe: colour that goes from clear to turquoise to deep blue as the seabed drops, foam and wave
  patterns driven by wind, simulated ripples from characters and boats ([Wccftech, VFX artist interview](https://wccftech.com/witcher-3-vfx-artist-talks-ps4-xbox-development-upgrades-water-shaders/)).
  Water and terrain shading are also covered in [Building the World of The Witcher 3 (SIGGRAPH 2015)](https://history.siggraph.org/wp-content/uploads/2022/10/2015-Talks-Krzyscin_Building-the-World-of-The-Witcher-3-Wild-Hunt.pdf).
- Observed: stormy seas with strong crest foam and spray; calm lakes that are mostly reflection (sky + shore) with
  small wind ripples.
- Technique: whether the ocean is FFT based is not confirmed by the sources found. The general FFT ocean method
  (Tessendorf: sum of many waves from a spectrum, height + horizontal displacement + normal maps per frame) is
  explained in e.g. [this write-up](https://jaynakum.github.io/blog/6/OceanRendering).

**Sea of Thieves (Rare, 2018, UE4)** — realistic simulation, stylised shading
- [The Technical Art of Sea of Thieves (SIGGRAPH 2018)](https://history.siggraph.org/wp-content/uploads/2022/09/2018-Talks-Ang_The-Technical-Art-of-Sea-of-Thieves.pdf):
  FFT ocean; colour blends a deep tint and a sub-surface tint by view angle, sun direction and a **wave peak mask**
  (light glowing through the thin crests); foam from a simulated mask mixed with artist textures, kept in a feedback
  buffer so it softens and spreads over time; calm water only has foam around objects that cut the surface, storms
  get foam everywhere. Not physically based on purpose.

**Uncharted (Naughty Dog)**
- [Water Technology of Uncharted (GDC 2012)](https://www.slideshare.net/slideshow/water-technologyofunchartedgdc2012/12977478):
  flow shader (artist-authored flow, the Valve-style flow map idea); foam travels with the flow and appears where a
  threshold on a gradient field is crossed (fast/converging flow).
- Rendering Rapids in Uncharted 4 (SIGGRAPH 2016 Advances course, C. Gonzalez-Ochoa): rapids built by stacking many
  small moving **wave particles**, which gives complex, non-repeating surface detail
  ([summary + reimplementation](https://github.com/acskyline/wave-particles-with-interactive-vortices)).

**Valve, Left 4 Dead 2 / Portal 2 — flow maps**
- [Water Flow in Portal 2 (Vlachos, SIGGRAPH 2010)](https://www.advances.realtimerendering.com/s2010/Vlachos-Waterflow(SIGGRAPH%202010%20Advanced%20RealTime%20Rendering%20Course).pdf):
  a 2D flow texture moves a tiled normal map; two layers half a cycle apart cross-fade so the reset never shows;
  a per-pixel noise offset on the phase hides the global "pulse"; debris/foam moves with the same flow. Our B-058 uses
  the two-layer part but not the phase noise.

**Crimson Desert (Pearl Abyss, BlackSpace engine)**
- FFT ocean plus a shallow-water simulation for creeks and rivers, so water flows around obstacles with real currents
  and ripples ([80.lv on the GDC 2025 showcase](https://80.lv/articles/pearl-abyss-demonstrated-crimson-desert-s-blackspace-engine-tech-advancements),
  [Wccftech](https://wccftech.com/crimson-desert-blackspace-engine-showcase-demonstrates-big-tech-advancements/)).
  Fan sources mention a wetness mask that keeps only the parts of a horse that touched the water wet.

**Horizon Forbidden West (Guerrilla)**
- Years of work on waves that actually break and collapse, plus full underwater traversal
  ([GamesRadar](https://gamesradar.com/horizon-forbidden-west-water-tech-took-years-to-develop)). No technical talk
  found.

**Atlas (Grapeshot, NVIDIA WaveWorks 2.0, GDC 2019)**
- [Interactive Water Simulation in Atlas](https://gpuopen.com/gdc-presentations/2019/gdc-2019-agtd6-interactive-water-simulation-in-atlas.pdf):
  spectrum ocean with interactive wakes; **foam from the Jacobian of the wave displacement** (where the surface folds
  /compresses, foam accumulates). Same idea as SoT's peak mask and our potential "compression" foam source.

**Assassin's Creed / Ubisoft La Forge**
- [Making waves: tiling and blending](https://www.ubisoft.com/en-us/studio/laforge/news/5WHMK3tLGMGsqhxmWls1Jw/making-waves-in-ocean-surface-rendering-using-tiling-and-blending):
  hides ocean tiling repetition by blending tiles, with an editable flow map for wave direction. Relevant to our
  4-component Gerstner waves, which repeat visibly.

### 2.2 Particle fluids in engines (closest to us)

**Niagara Fluids (UE5, FLIP)** — same architecture as ours: particles splatted into a grid and raymarched
([Epic docs](https://dev.epicgames.com/documentation/en-us/unreal-engine/fluid-simulation-in-unreal-engine---overview)).
The look layers in Epic's river demo ([80.lv breakdown](https://80.lv/articles/working-with-niagara-fluids-to-create-water-simulations)):
- Single Layer Water shading with absorption and (low) **scattering**; absorption about 0.6 / 0.05 / 0.005 per metre.
- **Foam intensity per particle**, rasterised to a screen-space target, blurred via mips, multiplied by an **advected
  foam texture** (large texture for shape, small for detail). "The foam intensity is physics, the texture is art."
- **Splash** sprites spawned where the grid is inside water with high velocity and vorticity; dithered masked
  flipbooks (cheap, sort correctly). Underwater splash sprites read as **bubbles**.
- Caustics on the floor; **sun sparkles** from the detail normal; the detail normal also adds a faked scattering tint.

**Single Layer Water (UE)**: physically based absorption + scattering coefficients + phase function, rendered in its
own pass after lighting ([Epic docs](https://dev.epicgames.com/documentation/en-us/unreal-engine/single-layer-water-shading-model-in-unreal-engine)).
Gives us the parameter vocabulary users already know.

**Sebastian Lague, Coding Adventure: Rendering Fluids (2024)**: screen-space and raymarched rendering, plus spray /
foam / bubble particles spawned from kinetic energy and velocity differences and classified by how many fluid
neighbours they have ([video page](https://rosetta.to/u/sebastianlague/coding-adventure-rendering-fluids),
[code](https://github.com/SebLague/Fluid-Sim)). Based on
[Ihmsen et al. 2012, Unified spray, foam and air bubbles for particle-based fluids](https://cg.informatik.uni-freiburg.de/publications/2012_CGI_sprayFoamBubbles.pdf):
potentials for trapped air (velocity difference between neighbours), wave crests (surface curvature moving
outwards) and kinetic energy; diffuse particles classified spray / foam / bubble by neighbour count.

**Screen-space fluid rendering** ([van der Laan, Green, Sainz, I3D 2009](https://www.win.tue.nl/~wstahw/edu/2IV05/andrei/particle_rendering/provided/p91-van_der_laan.pdf),
FleX uses this family): splat particle depths, smooth with curvature flow / bilateral filter, thickness pass for
absorption. Cheaper than a 3D grid at very high particle counts, but only the front surface. Not a replacement for our
raymarch (refraction through several surfaces, scale invariance), but its thickness and foam passes are a cheap
fallback idea for far LOD (B-042).

### 2.3 Stylised games

- **Zelda: Breath of the Wild / Tears of the Kingdom** (observed): crystal-clear shallow water with a strong tint ramp
  to deep teal, white foam bands where water meets rocks and shores, simple ripple rings from Link, soft specular.
  Community recreations build it from a depth-based colour ramp plus depth/intersection foam
  ([stylised water shader in Unity, 80.lv](https://80.lv/articles/stylized-water-shader-in-unity),
  [BotW toon shader recreation](https://github.com/ciro-unity/BotW-ToonShader)).
- **Wind Waker** (observed): opaque flat-shaded sea, white cartoon foam shapes and outlines around islands and
  objects, drawn patterns instead of realistic normals ([Unity forum recreation](https://discussions.unity.com/t/the-legend-of-zelda-wind-waker-styled-water/567867)).
- **Genshin Impact** (observed, no technical source found): two-tone shallow/deep gradient, bright thin shore foam,
  sparkly sun glitter, very clean surfaces.
- **Ghibli-style / anime rivers**: thin foam lines near the banks instead of turbulent foam; foam abstracted into
  patterns ([Unity nature shaders blog](https://unity.com/blog/engine-platform/nature-shaders-with-shader-graph-in-2022-lts)).
- Common stylised building blocks ([80.lv UE5 stylised water](https://80.lv/articles/breakdown-making-stylized-water-in-unreal-engine),
  [ArtStation river](https://veeds.artstation.com/projects/8B6NkO)): colour ramp by depth/thickness, intersection
  foam from scene depth, Voronoi edge noise for foam patterns, panning along straight UVs, sometimes fully opaque water.
- Sea of Thieves (above) sits in between: simulated waves, stylised colour and foam.

### 2.4 Real life

- **River structure** (whitewater and angling guides: [Whitewater Guidebook](https://www.whitewaterguidebook.com/what-are-the-different-types-of-river-currents/),
  [Field & Stream](https://www.fieldandstream.com/how-reading-trout-water-can-make-your-better-outdoorsman/)):
  - *Riffles*: shallow fast water over stones: broken, choppy surface, small standing waves, white specks.
  - *Pools*: deep and slow: smooth, mirror-like, darker colour.
  - *Seams / foam lines*: where fast meets slow water a line of bubbles and foam streaks forms and follows the main
    current; it is the main visual cue of where and how fast the water flows.
  - *Behind a rock*: a V-shaped wake with foam on both edges, a calm "cushion" right behind it, and an eddy that
    turns back upstream with a turbulent eddy line and boils.
  - *Plunge below a weir/drop*: white aerated water, then foam drifting downstream and thinning out.
- **Colour by depth**: pure water absorbs red most (Beer-Lambert), so clear water goes colourless -> cyan -> blue with
  depth; **scattering** by water and particles is what makes a deep body glow blue/green instead of turning black over a
  dark floor. Rivers and lakes carry sediment and algae: green-brown, the floor fades out within 0.5-2 m (turbidity).
- **Surface reflectance**: at grazing angles water is mostly a mirror (Fresnel), so far water shows the banks, trees
  and sky; near the viewer you look into it. Wind ripples break the mirror into streaks; calm pools keep sharp
  reflections.
- **Shorelines**: waves steepen and break in shallow water (shoaling); swash runs up the beach and leaves a dark wet
  band that dries over seconds; foam lines and bubbly lace at the breaking zone; shallow water shows bright caustics on
  the sand.
- **Wet surfaces**: wet sand, stone and wood are darker (water fills the pores, less diffuse scattering) and get a sharp
  specular sheen; a wet band above the waterline is one of the strongest "water is here" cues.
- **Caustics**: bright moving lines on the floor focused by surface ripples; strongest in shallow, clear water in sun
  (roughly the first 0.2-3 m), fading with depth and turbidity.

## 3. Feature list and gap table

Costs: rendering time per water volume at 1920x1080, Epic, RTX 3090, on top of today's (lake ~1.85 ms incl. density
map, river ~1.1 ms; budget in `Docs/Performance.md`: a 64^3 scene ~3 ms rendering). "S" < 0.05 ms, "M" 0.05-0.2 ms,
"L" 0.2-0.5 ms, "XL" > 0.5 ms or a new simulation system.

| # | Feature (who does it well) | Ours today | Gap | Cost | Task |
|---|---|---|---|---|---|
| 1 | Water body colour: scattering + absorption, deep water glows blue/green, river turbidity (SoT, Niagara/SLW, real life) | absorption only; colour only from the floor seen through it; uniform teal | no in-scattering, no turbidity / sediment, no shallow-deep variety; over a dark floor deep water goes black | S | **B-088** |
| 2 | Foam where the water is churned: behind rocks, below the weir, at impacts, seams, shore (all realistic games, Niagara, real life) | none | biggest single gap; river reads as glass | M (+1-2 MB) | **B-089** |
| 3 | Reflections of nearby geometry: SSR + probes/captures (RDR2, GTA VI, Witcher 3 lakes) | sky only, also indoors | banks, jetty, rocks, trees, rooms never reflect; sinks reflect a blue sky | L | **B-037** |
| 4 | Multi-scale normal detail along the flow, no pulsing, roughness at distance, sun glitter (Valve, Uncharted, Niagara) | one ripple scale, global phase, aliasing/flat at distance | river detail invisible from the overview; far water shimmers or goes flat; no glitter | S | **B-090** (+ B-058 note) |
| 5 | Soft waterline: depth fade where water meets the scene, intersection line (every game; stylised: foam line) | hard cut where surface meets geometry | hard edges; no contact cue | S | **B-091** |
| 6 | Wet edges: dark wet band above the waterline that dries out (GTA VI beaches, RDR2 banks, Crimson Desert) | none | strong realism cue missing | S-M (+0.25 MB) | **B-091** |
| 7 | Caustics on the floor in shallow water (GTA VI, Niagara demo, real life) | none (scene shadows only) | shallow lake/sea and clear basin look dull | S (procedural) | **B-092** |
| 8 | Volume box faces hidden: no glass-tank cut (all games: water ends at banks) | flat vertical water face where the fluid touches a closed volume wall that has no geometry in front | "aquarium" look at the lake front edge and the river ends | S | **B-093** |
| 9 | Ocean / lake waves without repetition, crest tint, shallow-water attenuation (Witcher 3, SoT, AC, Atlas) | 4 Gerstner components, visible cells, same everywhere | repetitive pattern; waves do not die in shallows; no crest glow | S-M | **B-094** (+ B-038 note) |
| 10 | Spray, splash, bubbles as secondary particles (Niagara, Lague/Ihmsen, GTA VI hull spray) | none | no airborne spray at the weir/shower/waves; no underwater bubbles | L-XL (sim + draw) | **B-095** (+ B-043 note) |
| 11 | Showcase scenery that shows these off: natural banks, riffle + pool, rocks of varied size, beach slope, darker riverbed (real life, every game) | box channel, light floor, uniform depth, pool box | the scene hides what the renderer can do | content | **B-096** |
| 12 | Sun highlight occluded by scene shadows (all games) | glint also inside shadows (jetty, banks) | sparkles where the sun cannot reach | M | **B-097** |
| 13 | Underwater view (fog, surface from below), fluid shadows (Horizon FW, Niagara) | none | camera inside water looks wrong | M | B-043 |
| 14 | Stylised mode: colour ramp/bands, foam outlines, simplified specular (BotW, Wind Waker, Genshin) | none (realistic only) | plugin users making stylised games have no option | S-M | **B-098** (Robin decides) |
| 15 | Far LOD: screen-space thickness/foam fallback, look features fade out with distance | none | needed once look layers are added | - | B-042 note |

## 4. Clear water on bright backgrounds (white sinks, tiles) — for B-083 / B-084

Real clear water in a white basin is visible almost only through secondary cues, and we have none of them yet:
1. **Refraction of lines behind it**: grout lines, the plughole rim and the basin edge bend and jump at the water
   edge. We have refraction, but a featureless white basin gives it nothing to bend: give the basin a visible feature
   (plughole, a faint texture, coloured grout) — content, B-083.
2. **Reflections of the room** (B-037): the brightest and darkest things in the room (mirror, tap, dark cabinet, the
   window) reflected in the surface make the water readable at once. Today it reflects a blue sky indoors, which on
   white reads as a faint tint at best.
3. **Specular highlights from the lights**: small sharp highlights from the ceiling lamp/window. We only have the sun;
   indoor scenes need the brightest local light or the reflection to give the glints (B-037 covers most of it).
4. **Caustics and edge shadow on the floor** (B-092): bright lines and a darker ring under the meniscus; on white
   porcelain these are the main cue.
5. **Foam / aeration** (B-089, B-095): a running tap and a shower are white where air is trapped (the impact point,
   the jet itself). A tap stream is mostly read as a white-ish, bright-edged column, not as clear glass.
6. **Wet surface** (B-091): a darker/glossier wet band around the water and on the tiles below the shower.
7. **Thin-stream visibility**: the jet must keep a minimum drawn thickness (B-084 rendering part).
Not recommended: tinting clear water blue to make it visible. It looks wrong next to the other cues; a small,
physically plausible scattering (B-088, "Tap Water" a bit milky when aerated) is fine.

## 5. Realistic vs stylised, and what to build first

- Every realistic reference wins on four things: colour by depth (absorption **and** scattering), foam that follows the
  flow and the obstacles, reflections of the surroundings, and soft/wet waterlines. Waves and caustics come after.
- The stylised references use the same information (depth/thickness, intersection, foam mask, flow) and only map it
  differently (ramps, bands, outlines). So build the data once (thickness, foam map, flow, wetness) and keep the
  shading switchable: the realistic look is the default, a stylised mode is a cheap later option (B-098).
- Budget: the first six look tasks together are estimated at +0.4-0.8 ms per water volume at Epic. Each gets its own
  off switch and scales with `Atlas.Quality` (Low/Medium drop SSR steps, foam detail and caustics), so a game can keep
  the plain water if it needs the time.
