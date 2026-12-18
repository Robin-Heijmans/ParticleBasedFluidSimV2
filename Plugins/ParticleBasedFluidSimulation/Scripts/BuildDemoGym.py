"""
BuildDemoGym.py - builds Content/DemoGym.umap (B-041 / B-052): one outdoor demo level with four areas that show the
Atlas fluid options: a volcano with a lava stream (+ a molten gold pour), a river between banks, a lake with waves and a
bathroom corner (shower + basin with drains).

How to rebuild the map (re-runnable: it deletes /Game/DemoGym and rebuilds it and its assets under /Game/DemoGym/):
  1. Close the editor (only one Unreal process at a time) and build the editor first (build_editor.bat).
  2. From the repo root, in PowerShell:  .\Plugins\ParticleBasedFluidSimulation\Scripts\DemoGymBuild.ps1
     (= UnrealEditor-Cmd.exe fluid_simulation.uproject -run=pythonscript -script=<this file>
        -EnablePlugins=PythonScriptPlugin,EditorScriptingUtilities,GeometryScripting -unattended -nosplash -nullrhi)
     GeometryScripting is only needed by this script (the volcano mesh). Look for "DEMOGYM saved True" in the output.
  3. Open /Game/DemoGym and press Play. Screenshots without the editor: DemoGymShots.ps1 (+ DemoGymShots.json),
     montage: DemoGymMontage.py. Everything is explained in Docs/ContentPipeline.md.

Everything is placed from the tables below, in each fluid volume's own unscaled local units (the "design frame" of an
area), so an area can be moved or rescaled by changing its volume transform (AREA_*["loc"/"yaw"/"pitch"/"scale"]).
Scenery is engine basic shapes plus a few generated meshes (GeometryScripting: the volcano and crucible are revolved
profiles, the rocks are noise-displaced spheres) with instances of one master material (world-space noise between two
colours, optional tile grid). Colliders that the fluid feels are Box / Sphere / Capsule components on the volume actor (static meshes are only
visuals: they have no collision, so the volumes do not count them as unsupported colliders; only the ground blocks).
The volumes must not overlap each other (a volume's box would act as a collider in another volume).
"""
import unreal, math

LOG = []
def p(s):
    LOG.append(str(s)); unreal.log("DEMOGYM " + str(s))

V = unreal.Vector
def R(pitch=0.0, yaw=0.0, roll=0.0):
    return unreal.Rotator(roll=roll, pitch=pitch, yaw=yaw)

MAP = "/Game/DemoGym"
DIR = "/Game/DemoGym"
EAL = unreal.EditorAssetLibrary
MEL = unreal.MaterialEditingLibrary
tools = unreal.AssetToolsHelpers.get_asset_tools()

# ------------------------------------------------------------------------------------------------------------------
# Map: start from a blank (non World Partition) level every time.
# ------------------------------------------------------------------------------------------------------------------
if EAL.does_asset_exist(MAP):
    EAL.delete_asset(MAP)
world = unreal.EditorLoadingAndSavingUtils.new_blank_map(False)
sub = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
for a in sub.get_all_level_actors():
    if not isinstance(a, unreal.WorldSettings):
        sub.destroy_actor(a)

# ------------------------------------------------------------------------------------------------------------------
# Materials: one small master material (two colours mixed by world-space noise) + instances.
# ------------------------------------------------------------------------------------------------------------------
GRID_HLSL = """
if (Size <= 0) return Base;
float3 g = abs(frac(WP / Size + 0.5) - 0.5) * Size;
float3 a = abs(N);
float d = (a.z >= a.x && a.z >= a.y) ? min(g.x, g.y) : ((a.y >= a.x) ? min(g.x, g.z) : min(g.y, g.z));
float m = 1.0 - smoothstep(Line * 0.5, Line, d);
return lerp(Base, Grout, m);
"""

def build_master():
    path = DIR + "/M_DemoGym_Surface"
    mat = unreal.load_asset(path) if EAL.does_asset_exist(path) else None
    if not mat:
        mat = tools.create_asset("M_DemoGym_Surface", DIR, unreal.Material, unreal.MaterialFactoryNew())
    MEL.delete_all_material_expressions(mat)
    def expr(cls, x, y):
        return MEL.create_material_expression(mat, cls, x, y)
    def vparam(name, val, x, y):
        e = expr(unreal.MaterialExpressionVectorParameter, x, y)
        e.set_editor_property("parameter_name", name)
        e.set_editor_property("default_value", unreal.LinearColor(*val))
        return e
    def sparam(name, val, x, y):
        e = expr(unreal.MaterialExpressionScalarParameter, x, y)
        e.set_editor_property("parameter_name", name)
        e.set_editor_property("default_value", val)
        return e
    ca = vparam("ColorA", (0.2, 0.2, 0.2, 1), -500, -200)
    cb = vparam("ColorB", (0.3, 0.3, 0.3, 1), -500, 0)
    wp = expr(unreal.MaterialExpressionWorldPosition, -1100, 200)
    ns = sparam("NoiseScale", 100.0, -1100, 320)
    div = expr(unreal.MaterialExpressionDivide, -900, 250)
    MEL.connect_material_expressions(wp, "", div, "A")
    MEL.connect_material_expressions(ns, "", div, "B")
    noise = expr(unreal.MaterialExpressionNoise, -700, 250)
    noise.set_editor_property("scale", 1.0)
    noise.set_editor_property("levels", 4)
    noise.set_editor_property("output_min", 0.0)
    noise.set_editor_property("output_max", 1.0)
    noise.set_editor_property("quality", 1)
    MEL.connect_material_expressions(div, "", noise, "Position")
    lerp = expr(unreal.MaterialExpressionLinearInterpolate, -250, 0)
    MEL.connect_material_expressions(ca, "", lerp, "A")
    MEL.connect_material_expressions(cb, "", lerp, "B")
    MEL.connect_material_expressions(noise, "", lerp, "Alpha")
    # Optional tile / block grid (GridSize > 0, world units): grout lines on the two world axes that lie in the surface
    # (picked by the vertex normal), so tiles stay square on any box without UVs.
    grid = expr(unreal.MaterialExpressionCustom, -50, 0)
    grid.set_editor_property("code", GRID_HLSL)
    grid.set_editor_property("output_type", unreal.CustomMaterialOutputType.CMOT_FLOAT3)
    grid.set_editor_property("description", "TileGrid")
    def cin(n):
        # FCustomInput has no keyword constructor in Python; its InputName is set from text
        ci = unreal.CustomInput()
        try:
            ci.set_editor_property("input_name", n)
        except Exception:
            ci.import_text('(InputName="%s")' % n)
        return ci
    grid.set_editor_property("inputs", [cin(n) for n in ("Base", "Grout", "WP", "N", "Size", "Line")])
    nrm = expr(unreal.MaterialExpressionVertexNormalWS, -500, 650)
    MEL.connect_material_expressions(lerp, "", grid, "Base")
    MEL.connect_material_expressions(vparam("GroutColor", (0.5, 0.5, 0.5, 1), -500, 550), "", grid, "Grout")
    MEL.connect_material_expressions(wp, "", grid, "WP")
    MEL.connect_material_expressions(nrm, "", grid, "N")
    MEL.connect_material_expressions(sparam("GridSize", 0.0, -500, 750), "", grid, "Size")
    MEL.connect_material_expressions(sparam("GridLine", 0.6, -500, 850), "", grid, "Line")
    MEL.connect_material_property(grid, "", unreal.MaterialProperty.MP_BASE_COLOR)
    rough = sparam("Roughness", 0.8, -250, 200)
    MEL.connect_material_property(rough, "", unreal.MaterialProperty.MP_ROUGHNESS)
    metal = sparam("Metallic", 0.0, -250, 300)
    MEL.connect_material_property(metal, "", unreal.MaterialProperty.MP_METALLIC)
    emis = vparam("Emissive", (0, 0, 0, 1), -500, 450)
    MEL.connect_material_property(emis, "", unreal.MaterialProperty.MP_EMISSIVE_COLOR)
    MEL.recompile_material(mat)
    EAL.save_loaded_asset(mat)
    return mat

MASTER = build_master()

def make_mi(name, a, b, scale=100.0, rough=0.8, metal=0.0, emissive=(0, 0, 0), grid=0.0, grout=(0.5, 0.5, 0.5), line=0.6):
    path = DIR + "/MI_DemoGym_" + name
    mi = unreal.load_asset(path) if EAL.does_asset_exist(path) else None
    if not mi:
        mi = tools.create_asset("MI_DemoGym_" + name, DIR, unreal.MaterialInstanceConstant, unreal.MaterialInstanceConstantFactoryNew())
    MEL.set_material_instance_parent(mi, MASTER)
    MEL.set_material_instance_vector_parameter_value(mi, "ColorA", unreal.LinearColor(*a, 1.0))
    MEL.set_material_instance_vector_parameter_value(mi, "ColorB", unreal.LinearColor(*b, 1.0))
    MEL.set_material_instance_vector_parameter_value(mi, "Emissive", unreal.LinearColor(*emissive, 1.0))
    MEL.set_material_instance_scalar_parameter_value(mi, "NoiseScale", scale)
    MEL.set_material_instance_scalar_parameter_value(mi, "Roughness", rough)
    MEL.set_material_instance_scalar_parameter_value(mi, "Metallic", metal)
    MEL.set_material_instance_scalar_parameter_value(mi, "GridSize", grid)
    MEL.set_material_instance_scalar_parameter_value(mi, "GridLine", line)
    MEL.set_material_instance_vector_parameter_value(mi, "GroutColor", unreal.LinearColor(*grout, 1.0))
    MEL.update_material_instance(mi)
    EAL.save_loaded_asset(mi)
    return mi

M = {
    "grass":   make_mi("Grass",   (0.07, 0.13, 0.03), (0.16, 0.22, 0.06), 400, 0.92),
    "meadow":  make_mi("Meadow",  (0.10, 0.16, 0.04), (0.20, 0.25, 0.08), 150, 0.9),
    "sand":    make_mi("Sand",    (0.50, 0.42, 0.29), (0.62, 0.53, 0.38), 90, 0.85),
    "riverbed":make_mi("Riverbed",(0.07, 0.065, 0.05), (0.17, 0.15, 0.11), 12, 0.6),   # dark wet stones: the water reads deeper
    "earth":   make_mi("Earth",   (0.16, 0.11, 0.07), (0.25, 0.19, 0.12), 60, 0.9),
    "basalt":  make_mi("Basalt",  (0.030, 0.027, 0.025), (0.075, 0.062, 0.055), 180, 0.9),
    "ash":     make_mi("Ash",     (0.09, 0.08, 0.075), (0.16, 0.14, 0.12), 120, 0.95),
    "rock":    make_mi("Rock",    (0.075, 0.07, 0.062), (0.19, 0.175, 0.15), 45, 0.85),
    "stone":   make_mi("Stone",   (0.36, 0.34, 0.31), (0.48, 0.46, 0.42), 35, 0.8),
    "wood":    make_mi("Wood",    (0.22, 0.12, 0.06), (0.33, 0.19, 0.10), 12, 0.75),
    "darkwood":make_mi("DarkWood",(0.07, 0.045, 0.03), (0.11, 0.07, 0.045), 20, 0.7),
    "tile":    make_mi("Tile",    (0.70, 0.72, 0.74), (0.78, 0.80, 0.82), 6, 0.25, grid=15.0, grout=(0.45, 0.45, 0.44), line=0.5),
    "tileblue":make_mi("TileBlue",(0.16, 0.34, 0.48), (0.22, 0.42, 0.56), 6, 0.25, grid=10.0, grout=(0.6, 0.62, 0.62), line=0.45),
    "floor":   make_mi("FloorTile",(0.30, 0.31, 0.32), (0.38, 0.39, 0.40), 8, 0.4, grid=30.0, grout=(0.12, 0.12, 0.12), line=0.8),
    "brick":   make_mi("Brick",   (0.16, 0.06, 0.035), (0.24, 0.10, 0.06), 10, 0.9, grid=12.0, grout=(0.12, 0.11, 0.10), line=0.9),
    "slabs":   make_mi("StoneSlabs",(0.30, 0.29, 0.27), (0.42, 0.40, 0.37), 25, 0.85, grid=40.0, grout=(0.12, 0.11, 0.10), line=1.2),
    "iron":    make_mi("Iron",    (0.05, 0.05, 0.05), (0.09, 0.085, 0.08), 20, 0.55, 1.0),
    "refract": make_mi("Refractory",(0.13, 0.11, 0.10), (0.24, 0.20, 0.17), 8, 0.9),
    "goldbar": make_mi("GoldBar", (1.0, 0.72, 0.30), (1.0, 0.78, 0.38), 30, 0.22, 1.0),
    "towel":   make_mi("Towel",   (0.55, 0.20, 0.10), (0.65, 0.26, 0.14), 4, 0.95),
    "mirror":  make_mi("Mirror",  (0.8, 0.82, 0.84), (0.82, 0.84, 0.86), 50, 0.12, 1.0),
    "ceramic": make_mi("Ceramic", (0.86, 0.86, 0.85), (0.90, 0.90, 0.89), 50, 0.12),
    "chrome":  make_mi("Chrome",  (0.90, 0.90, 0.92), (0.95, 0.95, 0.96), 50, 0.08, 1.0),
    "clay":    make_mi("Clay",    (0.25, 0.12, 0.06), (0.33, 0.17, 0.09), 20, 0.8),
    "dark":    make_mi("Dark",    (0.006, 0.006, 0.006), (0.012, 0.012, 0.012), 50, 1.0),
    "leaf":    make_mi("Leaf",    (0.03, 0.09, 0.02), (0.07, 0.15, 0.04), 40, 0.9),
    "board":   make_mi("SignBoard",(0.05, 0.035, 0.025), (0.07, 0.05, 0.035), 30, 0.8),
    "glow":    make_mi("CraterGlow",(0.0, 0.0, 0.0), (0.02, 0.005, 0.0), 30, 0.9, 0.0, (12.0, 3.0, 0.4)),
}

# ------------------------------------------------------------------------------------------------------------------
# Helpers
# ------------------------------------------------------------------------------------------------------------------
CUBE = unreal.load_asset("/Engine/BasicShapes/Cube")
SPHERE = unreal.load_asset("/Engine/BasicShapes/Sphere")
CYL = unreal.load_asset("/Engine/BasicShapes/Cylinder")
CONE = unreal.load_asset("/Engine/BasicShapes/Cone")
PHYS = unreal.CollisionChannel.ECC_PHYSICS_BODY

def visual(c, solid=False):
    # Scenery is visual only for the fluid: the volumes look for colliders with an overlap query on the PhysicsBody
    # channel, so a mesh that blocked it would be counted as an "unsupported collider". Only the ground keeps collision
    # (it never overlaps a volume); everything else has none.
    c.set_collision_profile_name("BlockAll" if solid else "NoCollision")

def mesh(label, m, loc, scale, rot=None, mat="rock", folder="DemoGym", shadow=True, solid=False):
    a = sub.spawn_actor_from_class(unreal.StaticMeshActor, loc, rot or R())
    a.set_actor_label(label)
    c = a.static_mesh_component
    c.set_static_mesh(m)
    c.set_material(0, M[mat])
    c.set_editor_property("cast_shadow", shadow)
    visual(c, solid)
    a.set_actor_scale3d(scale)
    a.set_folder_path(folder)
    return a

class Frame:
    """Local design frame of an area = the fluid volume's transform (uniform scale)."""
    def __init__(self, loc, yaw=0.0, pitch=0.0, roll=0.0, scale=1.0):
        self.loc = V(*loc); self.rot = R(pitch, yaw, roll); self.s = scale
        self.t = unreal.Transform(self.loc, self.rot, V(scale, scale, scale))
    def pos(self, x, y, z):
        return unreal.MathLibrary.transform_location(self.t, V(x, y, z))
    def rotw(self, pitch=0.0, yaw=0.0, roll=0.0):
        return unreal.MathLibrary.compose_rotators(R(pitch, yaw, roll), self.rot)
    def box(self, label, c, ext, rot=(0, 0, 0), mat="rock", folder="DemoGym", m=None, shadow=True):
        """Cube mesh centred at local c with local half extents ext, local rotation rot = (pitch, yaw, roll)."""
        return mesh(label, m or CUBE, self.pos(*c), V(ext[0] * 2 * self.s / 100.0, ext[1] * 2 * self.s / 100.0, ext[2] * 2 * self.s / 100.0), self.rotw(*rot), mat, folder, shadow)


SDS = unreal.get_engine_subsystem(unreal.SubobjectDataSubsystem)
SDL = unreal.SubobjectDataBlueprintFunctionLibrary
NEVER = unreal.PropertyAccessChangeNotifyMode.NEVER
FBV = unreal.FluidBoundingVolumeComponent

def vc(actor):
    # Always look the volume component up again: adding a component re-runs the Blueprint construction script, which
    # replaces the actor's components (a reference kept from before then points to a discarded object).
    return actor.get_component_by_class(FBV)

def set_dmap(actor, sp, res):
    """Density map resolution (texels per axis) of a volume: get the RenderQuality struct, change it, set it back."""
    rq = vc(actor).get_editor_property("render_quality")
    rq.set_editor_property("density_map_resolution", res)
    sp("render_quality", rq)

def add_comp(actor, cls, name):
    """Add an instance component (emitter, sink, collider) under the actor's fluid volume component."""
    handles = SDS.k2_gather_subobject_data_for_instance(actor)
    target = vc(actor)
    parent = None
    objs = [SDL.get_object(SDL.get_data(h)) for h in handles]
    for h, o in zip(handles, objs):
        if o is not None and isinstance(o, FBV):
            parent = h
    if parent is None:
        p("add_comp %s: volume component handle not found in %s (target %s)" % (name, [o.get_name() if o else None for o in objs], target.get_name()))
        parent = handles[0]
    params = unreal.AddNewSubobjectParams(parent_handle=parent, new_class=cls, blueprint_context=None)
    h, fail = SDS.add_new_subobject(params)
    if not fail.is_empty():
        p("add_comp %s failed: %s" % (name, fail))
    SDS.rename_subobject(h, unreal.Text(name))
    return SDL.get_object(SDL.get_data(h))

def pitch_down_sign():
    # Rotator pitch that turns +X towards -Z (sign check, so the tables do not depend on the convention)
    return 1.0 if R(pitch=10).get_forward_vector().z < 0 else -1.0
def roll_up_sign():
    # Rotator roll that turns +Y towards +Z
    return 1.0 if R(roll=10).get_right_vector().z > 0 else -1.0
PD = pitch_down_sign(); RU = roll_up_sign()

unreal.AssetRegistryHelpers.get_asset_registry().scan_paths_synchronous(["/ParticleBasedFluidSimulation", DIR], True)
BP_VOLUME = unreal.load_asset("/ParticleBasedFluidSimulation/BP_FluidVolume").generated_class()
FP = unreal.FluidPresetType

def spawn_volume(label, f, preset, box, folder):
    a = sub.spawn_actor_from_class(BP_VOLUME, f.loc, f.rot)
    a.set_actor_label(label)
    a.set_folder_path(folder)
    a.set_actor_location_and_rotation(f.loc, f.rot, False, False)
    a.set_actor_scale3d(V(f.s, f.s, f.s))
    def sp(k, v):
        vc(a).set_editor_property(k, v, NEVER)
    sp("scale_mode", unreal.FluidScaleMode.SCALE_EVERYTHING)
    sp("preset_asset", None)
    sp("preset", preset)
    vc(a).apply_preset()
    sp("box_extents", V(*box))
    sp("spawn_box_sizing", unreal.FluidSpawnBoxSizing.MANUAL)
    return a, sp

def spawn_grid(sp, c_min, c_max, spacing=1.71):
    """Spawn block between local corners c_min and c_max at rest spacing (Target Density 0.2)."""
    ext = [(c_max[i] - c_min[i]) / 2.0 for i in range(3)]
    off = [(c_max[i] + c_min[i]) / 2.0 for i in range(3)]
    n = [max(1, int(round(2 * ext[i] / spacing))) for i in range(3)]
    sp("spawn_box_extents", V(*ext)); sp("spawn_box_offset", V(*off))
    sp("num_particles_x", n[0]); sp("num_particles_y", n[1]); sp("num_particles_z", n[2])
    return n[0] * n[1] * n[2]

# Colliders added to the volume do not inherit its scale either (world scale 1, like emitters and sinks): their Box Extent /
# Radius / Half Height are world units, so the local sizes from the tables are multiplied by the actor scale. Their
# relative location is in the volume's local (scaled) space. Check with DemoGymShots "diag" (prints the scaled extents).
def box_collider(a, name, center, ext, rot=(0, 0, 0)):
    k = a.get_actor_scale3d().x
    b = add_comp(a, unreal.BoxComponent, name)
    b.set_editor_property("box_extent", V(*ext) * k)
    b.set_editor_property("relative_location", V(*center))
    b.set_editor_property("relative_rotation", R(*rot))
    b.set_collision_profile_name("OverlapAllDynamic")
    return b

def sphere_collider(a, name, center, radius):
    s = add_comp(a, unreal.SphereComponent, name)
    s.set_editor_property("sphere_radius", radius * a.get_actor_scale3d().x)
    s.set_editor_property("relative_location", V(*center))
    s.set_collision_profile_name("OverlapAllDynamic")
    return s

def capsule_collider(a, name, center, radius, half_height):
    k = a.get_actor_scale3d().x
    s = add_comp(a, unreal.CapsuleComponent, name)
    s.set_editor_property("capsule_radius", radius * k)
    s.set_editor_property("capsule_half_height", half_height * k)
    s.set_editor_property("relative_location", V(*center))
    s.set_collision_profile_name("OverlapAllDynamic")
    return s

# Emitter and sink components use absolute scale: their Radius / Box Extent are world units. The tables give them in the
# volume's local units (like everything else), so they are multiplied by the actor scale here. Speed is in local units.
def nozzle(a, name, center, rot, radius, rate, speed, spread=0.0, jitter=0.0, fade_in=0.5):
    radius *= a.get_actor_scale3d().x
    e = add_comp(a, unreal.FluidEmitterComponent, name)
    e.set_editor_property("placement", unreal.FluidEmitterPlacement.NOZZLE)
    e.set_editor_property("shape", unreal.FluidEmitterShape.DISC)
    e.set_editor_property("radius", radius)
    e.set_editor_property("rate", rate)
    e.set_editor_property("speed", speed)
    e.set_editor_property("spread_angle", spread)
    e.set_editor_property("speed_jitter", jitter)
    e.set_editor_property("fade_in_time", fade_in)
    e.set_editor_property("relative_location", V(*center))
    e.set_editor_property("relative_rotation", R(*rot))
    return e

def sink(a, name, center, ext=None, radius=None, max_rate=0.0):
    k = a.get_actor_scale3d().x
    s = add_comp(a, unreal.FluidSinkComponent, name)
    if radius is not None:
        radius *= k
        s.set_editor_property("shape", unreal.FluidSinkShape.SPHERE)
        s.set_editor_property("radius", radius)
    else:
        s.set_editor_property("shape", unreal.FluidSinkShape.BOX)
        s.set_editor_property("box_extent", V(*ext) * k)
    s.set_editor_property("max_rate", max_rate)
    s.set_editor_property("relative_location", V(*center))
    return s

def slab_along(p0, p1, thick, half_w):
    """Box (centre, half extents, pitch) whose top face runs from p0=(x,z) to p1=(x,z) in the local XZ plane."""
    dx, dz = p1[0] - p0[0], p1[1] - p0[1]
    L = math.hypot(dx, dz)
    ang = math.degrees(math.atan2(-dz, dx))  # positive = descending towards +X
    nx, nz = -dz / L, dx / L
    if nz < 0: nx, nz = -nx, -nz             # upward normal
    mx, mz = (p0[0] + p1[0]) / 2.0, (p0[1] + p1[1]) / 2.0
    return (mx - nx * thick / 2.0, mz - nz * thick / 2.0), (L / 2.0, half_w, thick / 2.0), PD * ang

def bank_along(q0, q1, thick, half_len):
    """Box whose top face runs from q0=(y,z) to q1=(y,z) in the local YZ plane (a river bank); returns centre, ext, roll."""
    dy, dz = q1[0] - q0[0], q1[1] - q0[1]
    L = math.hypot(dy, dz)
    ang = math.degrees(math.atan2(dz, dy))   # roll that turns +Y towards the bank direction
    ny, nz = -dz / L, dy / L
    if nz < 0: ny, nz = -ny, -nz
    my, mz = (q0[0] + q1[0]) / 2.0, (q0[1] + q1[1]) / 2.0
    return (my - ny * thick / 2.0, mz - nz * thick / 2.0), (half_len, L / 2.0, thick / 2.0), RU * ang

# GeometryScript: revolved profile (volcano with crater) -> static mesh asset, optionally roughened with Perlin noise
def revolve_asset(name, profile, steps=64, noise=None):
    dm = unreal.DynamicMesh()
    pts = [unreal.Vector2D(r, z) for r, z in profile]
    unreal.GeometryScript_Primitives.append_revolve_path(dm, unreal.GeometryScriptPrimitiveOptions(), unreal.Transform(), pts, unreal.GeometryScriptRevolveOptions(), steps, False)
    if noise:
        for mag, freq, seed in noise:
            perlin(dm, mag, freq, seed)
    return save_mesh(dm, name)

GROUND_Z = 0.0
def sign(label, loc, yaw, title, lines, folder):
    """Wooden sign: two posts, a dark board, a title and body text facing yaw."""
    rot = R(0, yaw, 0)
    fwd = rot.get_forward_vector(); right = rot.get_right_vector()
    w, h = 240.0, 120.0
    base = V(loc[0], loc[1], GROUND_Z)
    for k, sgn in (("L", -1), ("R", 1)):
        mesh("%s_Post%s" % (label, k), CYL, base + right * (sgn * (w / 2 - 15)) + V(0, 0, 80), V(0.1, 0.1, 1.6), rot, "wood", folder)
    bc = base + V(0, 0, 150)
    mesh(label + "_Board", CUBE, bc, V(0.06, w / 100.0, h / 100.0), rot, "board", folder)
    def text(name, txt, z, size, col):
        t = sub.spawn_actor_from_class(unreal.TextRenderActor, bc + fwd * 3.6 + V(0, 0, z), rot)
        t.set_actor_label("%s_%s" % (label, name)); t.set_folder_path(folder)
        tc = t.text_render
        tc.set_text(unreal.Text(txt))
        tc.set_editor_property("world_size", size)
        tc.set_editor_property("horizontal_alignment", unreal.HorizTextAligment.EHTA_CENTER)
        tc.set_editor_property("vertical_alignment", unreal.VerticalTextAligment.EVRTA_TEXT_TOP)
        tc.set_editor_property("text_render_color", col)
    text("Title", title, h / 2 - 8, 18.0, unreal.Color(r=255, g=214, b=150, a=255))
    text("Body", "\n".join(lines), h / 2 - 34, 8.6, unreal.Color(r=235, g=235, b=235, a=255))

def tree(label, x, y, h=380.0, folder="DemoGym/Scenery"):
    mesh(label + "_Trunk", CYL, V(x, y, GROUND_Z + h * 0.2), V(0.22, 0.22, h * 0.4 / 100.0), mat="wood", folder=folder)
    mesh(label + "_Crown", CONE, V(x, y, GROUND_Z + h * 0.62), V(h * 0.0045, h * 0.0045, h * 0.75 / 100.0), mat="leaf", folder=folder)

def boulder(label, x, y, z, sx, sy, sz, yaw=0.0, mat="rock", folder="DemoGym/Scenery"):
    mesh(label, ROCKS[sum(map(ord, label)) % len(ROCKS)], V(x, y, z), V(sx, sy, sz), R(0, yaw, 0), mat, folder)

def densify(profile, step):
    """Insert points along a (r, z) polyline so no segment is longer than step (for noise displacement)."""
    out = [profile[0]]
    for (r0, z0), (r1, z1) in zip(profile, profile[1:]):
        n = max(1, int(math.ceil(math.hypot(r1 - r0, z1 - z0) / step)))
        out += [(r0 + (r1 - r0) * i / n, z0 + (z1 - z0) * i / n) for i in range(1, n + 1)]
    return out

def perlin(dm, magnitude, frequency, seed):
    """Displace a dynamic mesh along its normals with Perlin noise (GeometryScript)."""
    o = unreal.GeometryScriptPerlinNoiseOptions()
    layer = o.get_editor_property("base_layer")
    layer.set_editor_property("magnitude", magnitude)
    layer.set_editor_property("frequency", frequency)
    layer.set_editor_property("random_seed", seed)
    o.set_editor_property("base_layer", layer)
    o.set_editor_property("apply_along_normal", True)
    unreal.GeometryScript_MeshDeformers.apply_perlin_noise_to_mesh(dm, unreal.GeometryScriptMeshSelection(), o)

def save_mesh(dm, name):
    unreal.GeometryScript_Normals.compute_split_normals(dm, unreal.GeometryScriptSplitNormalsOptions(), unreal.GeometryScriptCalculateNormalsOptions())
    path = DIR + "/Meshes/SM_DemoGym_" + name
    if EAL.does_asset_exist(path):
        EAL.delete_asset(path)
    copts = unreal.GeometryScriptCreateNewStaticMeshAssetOptions()
    copts.set_editor_property("enable_collision", False)
    sm, outcome = unreal.GeometryScript_NewAssetUtils.create_new_static_mesh_asset_from_mesh(dm, path, copts)
    p("mesh %s: %s" % (name, outcome))
    EAL.save_loaded_asset(sm)
    return sm

def rock_asset(name, seed):
    """Lumpy boulder, 100 units across like the engine sphere (so it scales the same): lat-long sphere + Perlin noise."""
    dm = unreal.DynamicMesh()
    unreal.GeometryScript_Primitives.append_sphere_lat_long(dm, unreal.GeometryScriptPrimitiveOptions(), unreal.Transform(), radius=50.0, steps_phi=14, steps_theta=20)
    perlin(dm, 13.0, 0.018, seed)
    perlin(dm, 4.0, 0.06, seed + 7)
    return save_mesh(dm, name)

ROCKS = [rock_asset("RockA", 3), rock_asset("RockB", 11), rock_asset("RockC", 29)]
def rock(label, loc, scale, rot=None, mat="rock", folder="DemoGym", i=None):
    return mesh(label, ROCKS[(i if i is not None else sum(map(ord, label))) % len(ROCKS)], loc, scale, rot, mat, folder)

# ------------------------------------------------------------------------------------------------------------------
# Layout (world, cm). The player looks along +X from the south. Ground top at z = 0.
#   left (-Y): bathroom (front), foundry (middle), volcano (back)      right (+Y): lake (front), river (back)
# Each area is built in its volume's local units ("box" = Box Extents); "scale" = actor scale (Scale Everything).
# ------------------------------------------------------------------------------------------------------------------
AREA_LAVA   = dict(loc=(1150.0, -1000.0, 201.0), yaw=180.0, pitch=0.0, scale=5.0, box=(110.0, 24.0, 40.0))
LAVA_RAMP_DEG = 25.0       # ramp angle: below the ~21 deg the Lava yield holds, so the lava only moves where the vent pushes it
                           # (above it, lava slides freely, speeds up and thins into an invisible film)
LAVA_VENT_H = 6.0          # vent = a Volume Face inflow in the -X wall, this high (local units), the channel's width
LAVA_WALL_FRICTION = 0.0
LAVA_SPEED = 10.0          # inflow speed (local units/s): the stream creeps down at about this speed as a thick tongue
FOUNDRY_PRESET = unreal.FluidPresetType.MOLTEN_GOLD; FOUNDRY_NAME = "Molten Gold"
RIVER_DMAP = 128          # river density map resolution (along the longest axis); 192 = 27.5 MB instead of 10.5 MB and not needed
# Small volumes get a coarser density map: its cost is per texel (res^3), not per particle. At 128 the basin
# (280 particles) cost as much render time as the lake (26k). Bench B-041: 6 volumes at 128 = 4.05 ms density map.
FOUNDRY_DMAP = 96
SHOWER_DMAP = 96
BASIN_DMAP = 64
AREA_METAL  = dict(loc=(650.0, -420.0, 60.0), yaw=90.0, pitch=0.0, scale=2.5, box=(30.0, 13.0, 12.0))
AREA_RIVER  = dict(loc=(1550.0, 800.0, 0.0), yaw=180.0, pitch=-0.75, scale=4.0, box=(100.0, 30.0, 14.0))
AREA_LAKE   = dict(loc=(460.0, 900.0, -6.0), yaw=0.0, pitch=0.0, scale=4.0, box=(90.0, 60.0, 12.0))
AREA_SHOWER = dict(loc=(258.0, -855.0, 104.0), yaw=0.0, pitch=0.0, scale=2.5, box=(16.0, 16.0, 40.0))
AREA_BASIN  = dict(loc=(272.0, -650.0, 96.0), yaw=0.0, pitch=0.0, scale=2.0, box=(12.0, 8.0, 8.0))

def frame_of(A):
    return Frame(A["loc"], A["yaw"], A["pitch"], 0.0, A["scale"])

created = []

# ================================== 1. VOLCANO (Lava preset) ======================================================
F = frame_of(AREA_LAVA); FD = "DemoGym/1_Volcano"
a, sp = spawn_volume("Lava_Volcano", F, FP.LAVA, AREA_LAVA["box"], FD)
BX, BY, BZ = AREA_LAVA["box"]
RAMP_DEG = LAVA_RAMP_DEG
SLOPE = math.tan(math.radians(RAMP_DEG))
TOP_Z = 20.0                                 # ramp height at the -X wall
RAMP_END_X = -BX + (TOP_Z + BZ) / SLOPE      # where the ramp meets the floor (the pool starts)
CH_HW = 9.0                                  # half width of the lava channel on the ramp (levees keep the stream thick)
LEVEE_H = 7.0                                # levee height above the ramp (low enough to see the stream from the side)
# ramp collider: a little steeper than the ~21 degrees the lava's yield strength holds a thin layer on; a thick stream
# (wide vent, high rate, narrow channel) creeps down it as one ribbon instead of a fast invisible film
p0 = (-BX - 12.0, TOP_Z + 12.0 * SLOPE); p1 = (RAMP_END_X, -BZ)
rc, rext, rpitch = slab_along(p0, p1, 24.0, BY + 6.0)
box_collider(a, "Collider_Ramp", (rc[0], 0.0, rc[1]), rext, (rpitch, 0, 0))
F.box("Lava_ChannelBed", (rc[0], 0.0, rc[1] - 0.3), (rext[0], CH_HW + 7.0, rext[2]), (rpitch, 0, 0), "basalt", FD)
for side, sgn in (("L", -1), ("R", 1)):
    lc, lext, lp = slab_along((p0[0], p0[1] + LEVEE_H), (p1[0], p1[1] + LEVEE_H), 14.0, 2.5)
    box_collider(a, "Collider_Levee" + side, (lc[0], sgn * (CH_HW + 2.5), lc[1]), lext, (lp, 0, 0))
    F.box("Lava_Levee" + side, (lc[0], sgn * (CH_HW + 2.5), lc[1]), (lext[0], 2.6, lext[2]), (lp, 0, 0), "basalt", FD)
    # loose blocks along the levee crests (visual)
    for j in range(7):
        t = (j + 0.5) / 7.0
        x = p0[0] + (p1[0] - p0[0]) * t; z = p0[1] + (p1[1] - p0[1]) * t + LEVEE_H
        s = 2.6 + (j * 37 % 5) * 0.4
        rock("Lava_LeveeRock%s%d" % (side, j), F.pos(x, sgn * (CH_HW + 4.0 + (j % 2)), z + 0.5),
             V(s * 2.4 * F.s / 100.0, s * 1.8 * F.s / 100.0, s * 1.3 * F.s / 100.0), F.rotw(0, 40.0 * j, 0), "basalt", FD, j)
pool_len = BX - RAMP_END_X
PX = (RAMP_END_X + BX) / 2.0
F.box("Lava_PoolFloor", (PX, 0, -BZ - 3.0), (pool_len / 2.0 + 10.0, BY + 10.0, 3.0), (0, 0, 0), "basalt", FD)
for side, sgn in (("L", -1), ("R", 1)):
    F.box("Lava_PoolRim" + side, (PX + 2.0, sgn * (BY + 4.0), -BZ + 4.0), (pool_len / 2.0 + 6.0, 4.0, 4.0), (0, 0, 0), "basalt", FD)
    for j in range(6):
        x = RAMP_END_X - 6.0 + (pool_len + 6.0) * (j + 0.3) / 6.0
        s = 4.0 + (j * 53 % 7) * 0.5
        rock("Lava_RimRock%s%d" % (side, j), F.pos(x, sgn * (BY + 5.0 + (j % 3)), -BZ + 5.0),
             V(s * 2.4 * F.s / 100.0, s * 1.9 * F.s / 100.0, s * 1.5 * F.s / 100.0), F.rotw(0, 33.0 * j + 10.0 * sgn, 0), "basalt", FD, j + 1)
# emitter: a Volume Face inflow in the -X wall at the top of the channel (the vent); it pushes a thick tongue of lava down
# the gentle ramp. Sink: a lava tube under a rock mound at the end of the pool.
e = add_comp(a, unreal.FluidEmitterComponent, "Emitter_Vent")
e.set_editor_property("placement", unreal.FluidEmitterPlacement.VOLUME_FACE)
e.set_editor_property("face", unreal.FluidVolumeFace.NEG_X)
e.set_editor_property("face_size", unreal.Vector2D(CH_HW / BY, LAVA_VENT_H / 2.0 / BZ))
e.set_editor_property("face_offset", unreal.Vector2D(0.0, (TOP_Z + LAVA_VENT_H / 2.0) / (BZ - LAVA_VENT_H / 2.0)))
e.set_editor_property("speed", LAVA_SPEED)
e.set_editor_property("fade_in_time", 1.0)
e.set_editor_property("relative_location", V(-BX + 2.0, 0, TOP_Z))
LAVA_RATE = int(round(2 * CH_HW / 1.71) * round(LAVA_VENT_H / 1.71) * LAVA_SPEED / 1.71)   # particles/s (rest spacing 1.71)
VENT_X = -BX
VENT_Z = TOP_Z + LAVA_VENT_H / 2.0
POOL_DEPTH = 3.0
SINK_X0 = BX - 16.0
sink(a, "Sink_LavaTube", ((SINK_X0 + BX) / 2.0, 0.0, -BZ + POOL_DEPTH + 10.0), ext=((BX - SINK_X0) / 2.0, BY, 10.0))
# resting lava does not run to the tube on a flat floor (yield), so a rate-limited sink under the whole pool floor takes
# 80 % of the inflow away invisibly: the pool fills over about two minutes to Max Particles, after which the vent keeps
# flowing at the sink's rate (at the cap an emitter only emits what is removed; a sink the lava never reaches would let the
# whole stream stop and crust over)
POOL_SINK_X0 = RAMP_END_X + 4.0
sink(a, "Sink_PoolFloor", ((POOL_SINK_X0 + SINK_X0) / 2.0, 0.0, -BZ + 0.6), ext=((SINK_X0 - POOL_SINK_X0) / 2.0, BY, 0.6), max_rate=LAVA_RATE * 0.8)
rock("Lava_TubeHill", F.pos(BX - 1.0, 0.0, -BZ + 1.0), V(17.0 * 2 * F.s / 100.0, (BY + 9.0) * 2 * F.s / 100.0, 15.0 * 2 * F.s / 100.0), F.rotw(0, 0, 0), "basalt", FD, 0)
mesh("Lava_VentMouth", CYL, F.pos(VENT_X - 0.6, 0.0, VENT_Z), V(LAVA_VENT_H * 1.6 * F.s / 100.0, CH_HW * 2.2 * F.s / 100.0, 0.02), F.rotw(PD * 90.0, 0, 0), "dark", FD, shadow=False)
mesh("Lava_TubeMouth", CYL, F.pos(SINK_X0 - 2.5, 0.0, -BZ), V(15.0 * 2 * F.s / 100.0, 15.0 * 2 * F.s / 100.0, 0.02), F.rotw(PD * 90.0, 0, 0), "dark", FD, shadow=False)
# vent: a spatter mound around the nozzle (lava comes out of a mouth in the flank)
for j, (dy, dz, s) in enumerate([(-CH_HW - 3.0, 0.0, 6.0), (CH_HW + 3.0, 0.5, 6.5), (0.0, LAVA_VENT_H / 2.0 + 5.0, 7.0), (-7.0, LAVA_VENT_H / 2.0 + 3.0, 5.5), (7.5, LAVA_VENT_H / 2.0 + 3.5, 5.5)]):
    rock("Lava_VentRock%d" % j, F.pos(VENT_X - 4.0, dy, VENT_Z + dz), V(s * 2 * F.s / 100.0, s * 1.8 * F.s / 100.0, s * 1.6 * F.s / 100.0), F.rotw(0, 50.0 * j, 0), "basalt", FD, j)
# the pool starts filled to POOL_DEPTH (it would take a minute to fill from the vent)
n = spawn_grid(sp, (RAMP_END_X + 2.0, -BY + 1.0, -BZ + 0.5), (SINK_X0 - 1.0, BY - 1.0, -BZ + POOL_DEPTH))
sp("max_particles", 9000)
if LAVA_WALL_FRICTION > 0:
    st = vc(a).get_editor_property("settings"); st.set_editor_property("wall_friction", LAVA_WALL_FRICTION); sp("settings", st)
    sp("preset", FP.CUSTOM)   # Lava + Wall Friction: Custom, so loading the level keeps the edited value
p("lava spawn %d, ramp end x %.1f, pool %.1f x %.1f" % (n, RAMP_END_X, pool_len, 2 * BY))
created.append(("Lava_Volcano", a))
# volcano cone with a crater (revolved profile, axis behind the -X wall): the lower flank has the ramp's slope and runs
# through it, the upper flank is steeper (40 degrees) up to the crater rim. Perlin noise roughens it; it sits a little
# lower than the channel (the channel bed and levees are thick boxes, so the noise never shows through them).
XA = -205.0
S = F.s
RK = -BX - XA                                # radius where the lower flank passes the top of the ramp (z = TOP_Z)
H_RIM = 75.0
r_base = RK + (TOP_Z + BZ) / SLOPE
r_rim = RK - (H_RIM - TOP_Z) / math.tan(math.radians(40.0))
def zr(z): return (z + BZ) * S
profile = [(r_base * S + 160.0, -60.0), (r_base * S, 0.0), (RK * S, zr(TOP_Z)), (r_rim * S, zr(H_RIM)), ((r_rim - 5) * S, zr(H_RIM + 3)),
           ((r_rim - 13) * S, zr(H_RIM - 9)), (0.0, zr(H_RIM - 12))]
profile = densify([(r, z - 1.5 * S - 55.0) for r, z in profile], 40.0)
VOLC = revolve_asset("Volcano", profile, 120, noise=[(50.0, 0.004, 5), (14.0, 0.015, 17)])
cb = F.pos(XA, 0.0, -BZ)
mesh("Volcano", VOLC, V(cb.x, cb.y, GROUND_Z), V(1, 1, 1), R(), "basalt", FD)
crater = F.pos(XA, 0.0, H_RIM - 12.5)
mesh("Volcano_CraterLava", CYL, crater + V(0, 0, -30.0), V((r_rim - 11) * S / 50.0, (r_rim - 11) * S / 50.0, 0.04), R(), "glow", FD, shadow=False)
pl = sub.spawn_actor_from_class(unreal.PointLight, crater + V(0, 0, 150), R())
pl.set_actor_label("Volcano_CraterGlow"); pl.set_folder_path(FD)
plc = pl.point_light_component
plc.set_editor_property("intensity", 3000.0)
plc.set_editor_property("attenuation_radius", 1200.0)
plc.set_editor_property("light_color", unreal.Color(r=255, g=110, b=40, a=255))
plc.set_editor_property("cast_shadows", False)
# basalt blocks scattered on the lower flanks
for j in range(10):
    ang = math.radians(-70.0 + j * 16.0 + (j * 37 % 9))
    rr = r_base * S * (0.55 + 0.35 * ((j * 7) % 5) / 4.0)
    q = V(cb.x + math.cos(ang + math.pi) * rr, cb.y + math.sin(ang + math.pi) * rr, GROUND_Z)
    s = 60.0 + (j * 29 % 5) * 25.0
    boulder("Volcano_Block%d" % j, q.x, q.y, GROUND_Z + s * 0.2, s / 100.0 * 1.4, s / 100.0 * 1.1, s / 100.0 * 0.8, j * 41.0, "basalt", FD)
p("volcano: rim r %.1f base r %.1f (local)" % (r_rim, r_base))
sign("Sign_Volcano", (420.0, -1240.0), 180.0, "VOLCANO",
     ["Preset: Lava (yield strength, Emissive: crust, glow)", "Volume Face emitter = vent, %d particles/s" % LAVA_RATE,
      "%g deg ramp (below the yield angle) + levees" % RAMP_DEG, "= box colliders; box sinks = lava tube", "Scale Everything x5"], FD)

# ================================== 1b. FOUNDRY (Molten Gold, surface tension) ====================================
F = frame_of(AREA_METAL); FD = "DemoGym/1b_Foundry"
a, sp = spawn_volume("MoltenGold_Pour", F, FOUNDRY_PRESET, AREA_METAL["box"], FD)
BX, BY, BZ = AREA_METAL["box"]
sp("start_empty", True)
spawn_grid(sp, (-2.0, -2.0, -2.0), (2.0, 2.0, 2.0))   # unused (Start Empty), but a valid block: no Auto Size warning
sp("max_particles", 5000)
set_dmap(a, sp, FOUNDRY_DMAP)
NOZ = (-BX + 4.0, 0.0, -BZ + 12.0)
nozzle(a, "Emitter_Crucible", NOZ, (PD * 60.0, 0, 0), 2.4, 150.0, 4.0, 0.0, 0.0, 0.5)
sink(a, "Sink_Mould", (BX - 4.0, 0.0, -BZ + 3.0), ext=(4.0, BY, 4.0))
rc, rext, rpitch = slab_along((-BX - 4.0, -BZ + 4.0), (BX + 4.0, -BZ + 0.2), 6.0, BY + 3.0)
box_collider(a, "Collider_Runner", (rc[0], 0.0, rc[1]), rext, (rpitch, 0, 0))
F.box("Foundry_SandBed", (rc[0], 0.0, rc[1] - 0.2), (rext[0], BY + 3.0, rext[2]), (rpitch, 0, 0), "sand", FD)
for side, sgn in (("L", -1), ("R", 1)):
    F.box("Foundry_Wall" + side, (0.0, sgn * (BY + 2.5), -BZ + 4.0), (BX + 4.0, 2.5, 5.0), (0, 0, 0), "brick", FD)
F.box("Foundry_WallEnd", (BX + 2.5, 0.0, -BZ + 4.0), (2.5, BY + 5.0, 5.0), (0, 0, 0), "brick", FD)
GZ = (GROUND_Z - AREA_METAL["loc"][2]) / F.s           # ground height in local units
F.box("Foundry_Table", (4.0, 0.0, (GZ - BZ) / 2.0 - 0.5), (BX + 14.0, BY + 6.0, (-BZ - GZ) / 2.0 - 0.5), (0, 0, 0), "brick", FD)
F.box("Foundry_BackWall", (0.0, -(BY + 16.0), GZ + 30.0), (BX + 22.0, 2.0, 30.0), (0, 0, 0), "brick", FD)
F.box("Foundry_Floor", (0.0, 0.0, GZ + 0.2), (BX + 26.0, BY + 22.0, 0.2), (0, 0, 0), "slabs", FD, shadow=False)
# crucible: revolved cup (refractory clay) tipped 110 degrees on an iron stand, its lip just above the nozzle
cup = revolve_asset("Crucible", [(0.0, 0.0), (13.0, 0.0), (16.0, 3.0), (17.5, 28.0), (19.5, 30.0), (19.5, 32.0), (15.5, 32.0), (14.5, 8.0), (12.0, 6.0), (0.0, 6.0)], 40)
TIP = 110.0
mouth = (NOZ[0] - 2.0, 0.0, NOZ[2] + 2.0)
ax = (math.sin(math.radians(TIP)), math.cos(math.radians(TIP)))       # cup axis (local x, z) after the tip (pitch turns +Z to +X)
CUP = 32.0 / F.s                                                      # cup height in local units (the mesh is 1:1 in cm)
pivot = (mouth[0] - ax[0] * CUP, 0.0, mouth[2] - ax[1] * CUP)
mesh("Foundry_Crucible", cup, F.pos(*pivot), V(1, 1, 1), F.rotw(PD * TIP, 0, 0), "refract", FD)
mid = (pivot[0] + ax[0] * CUP / 2.0, 0.0, pivot[2] + ax[1] * CUP / 2.0)
for side, sgn in (("L", -1), ("R", 1)):
    h = mid[2] - (-BZ)
    F.box("Foundry_StandPost" + side, (mid[0], sgn * 10.5, -BZ + h / 2.0), (0.8, 0.8, h / 2.0 + 0.8), (0, 0, 0), "iron", FD)
mesh("Foundry_StandAxle", CYL, F.pos(*mid), V(0.06, 0.06, 22.0 * F.s / 100.0), F.rotw(0, 0, 90.0), "iron", FD)
# ingot mould (iron tray with dividers) over the sink, and a stack of finished bars
F.box("Foundry_MouldBase", (BX - 4.0, 0.0, -BZ + 0.3), (4.6, BY + 0.6, 0.4), (0, 0, 0), "iron", FD)
for j, y in enumerate((-BY - 0.3, -BY / 3.0, BY / 3.0, BY + 0.3)):
    F.box("Foundry_MouldDivider%d" % j, (BX - 4.0, y, -BZ + 1.2), (4.6, 0.3, 1.0), (0, 0, 0), "iron", FD)
F.box("Foundry_MouldEnd", (BX + 0.4, 0.0, -BZ + 1.2), (0.3, BY + 0.6, 1.0), (0, 0, 0), "iron", FD)
for j, (y, z) in enumerate([(-3.4, 0.0), (0.0, 0.0), (3.4, 0.0), (-1.7, 1.6), (1.7, 1.6)]):
    F.box("Foundry_GoldBar%d" % j, (BX + 10.0, y, -BZ - 1.0 + 0.8 + z), (4.0, 1.5, 0.8), (0, 0, 0), "goldbar", FD)
sign("Sign_Foundry", (470.0, -180.0), 180.0, "FOUNDRY",
     ["Preset: %s (Metal shading)" % FOUNDRY_NAME, "Surface Tension: beads, rounded front",
      "Nozzle emitter = crucible (150/s), box sink = mould", "Runner = tilted box collider", "Scale Everything x2.5"], FD)
created.append(("MoltenGold_Pour", a))

# ================================== 2. RIVER (Blue Water) =========================================================
F = frame_of(AREA_RIVER); FD = "DemoGym/2_River"
a, sp = spawn_volume("River_BlueWater", F, FP.BLUE_WATER, AREA_RIVER["box"], FD)
BX, BY, BZ = AREA_RIVER["box"]
sp("start_empty", True)
sp("max_particles", 40000)
set_dmap(a, sp, RIVER_DMAP)
of = vc(a).get_editor_property("open_faces"); of.set_editor_property("pos_x", True); sp("open_faces", of)
BED_HW = 14.0             # half width of the flat bed
BANK_IN = 24.0            # where the bank slope reaches the bank top (steep banks: the waterline moves little with the level)
BANK_TOP = 0.0            # bank tops = local z 0 (meadow level)
WEIR_H = 4.0              # a stone weir upstream of the bridge holds the water about 10 units deep
WEIR_X = BX - 36.0
WATER_Z = -BZ + WEIR_H + 0.5
for side, sgn in (("L", -1), ("R", 1)):
    d = (BANK_IN - BED_HW, BANK_TOP + BZ); dl = math.hypot(*d); d = (d[0] / dl, d[1] / dl)
    lo = (BED_HW - 6.0 * d[0], -BZ - 6.0 * d[1])          # bed edge, extended below the floor
    q0, q1 = (lo, (BANK_IN, BANK_TOP)) if sgn > 0 else ((-BANK_IN, BANK_TOP), (-lo[0], lo[1]))
    bc, bext, broll = bank_along(q0, q1, 16.0, BX + 2.0)
    box_collider(a, "Collider_Bank" + side, (0.0, bc[0], bc[1]), bext, (0, 0, broll))
    F.box("River_Bank" + side, (0.0, bc[0], bc[1] + 0.25), (BX + 10.0, bext[1], bext[2]), (0, 0, broll), "earth", FD)
    box_collider(a, "Collider_BankTop" + side, (0.0, sgn * (BANK_IN + BY + 4.0) / 2.0, BANK_TOP - 4.0), (BX + 2.0, (BY + 4.0 - BANK_IN) / 2.0, 4.0))
    F.box("River_Meadow" + side, (0.0, sgn * (BANK_IN + BY + 40.0) / 2.0, BANK_TOP - 3.0), (BX + 10.0, (BY + 40.0 - BANK_IN) / 2.0, 3.0), (0, 0, 0), "meadow", FD)
    # stones along the waterline (visual): they break up the line where the water meets the bank
    y_wl = BED_HW + (BANK_IN - BED_HW) * (WATER_Z + BZ) / (BANK_TOP + BZ)
    j = 0; x = -BX + 5.0
    while x < WEIR_X - 4.0:
        s = 2.2 + ((j * 7 + (3 if sgn > 0 else 0)) % 6) * 0.6
        rock("River_BankStone%s%02d" % (side, j), F.pos(x, sgn * (y_wl + 0.2 + ((j * 5) % 4) * 0.7), WATER_Z - 0.9 + ((j * 3) % 3) * 0.4),
             V(s * 2.8 * F.s / 100.0, s * 2.0 * F.s / 100.0, s * 1.1 * F.s / 100.0), F.rotw(0, 37.0 * j + 20.0 * sgn, 0), "rock", FD, j)
        x += 6.0 + (j * 13 % 7) * 1.3; j += 1
F.box("River_Bed", (0.0, 0.0, -BZ - 3.0), (BX + 10.0, BY, 3.0), (0, 0, 0), "riverbed", FD)
# rocks in the stream: sphere colliders; the visual rocks are ~15 % bigger (the density field reaches a little into a collider)
for i, (x, y, r) in enumerate([(-45.0, 4.0, 6.5), (-5.0, -6.0, 5.5), (30.0, 6.0, 5.0)]):
    z = -BZ + r * 0.8           # resting on the bed, the top well out of the water
    sphere_collider(a, "Collider_Rock%d" % i, (x, y, z), r)
    rock("River_Rock%d" % i, F.pos(x, y, z), V(r * 2.3 * F.s / 100.0, r * 2.3 * F.s / 100.0, r * 2.2 * F.s / 100.0), F.rotw(0, i * 40.0, 0), "rock", FD, i)
# weir: box collider across the bed, stone slabs on top
box_collider(a, "Collider_Weir", (WEIR_X, 0.0, -BZ + WEIR_H / 2.0), (2.5, BANK_IN, WEIR_H / 2.0))
F.box("River_Weir", (WEIR_X, 0.0, -BZ + WEIR_H / 2.0 - 1.0), (2.6, BANK_IN + 2.0, WEIR_H / 2.0 + 1.0), (0, 0, 0), "slabs", FD)
# inflow: the lower middle of the -X face (between the banks); outflow: the +X face is open (it runs out under the bridge)
e = add_comp(a, unreal.FluidEmitterComponent, "Emitter_Spring")
e.set_editor_property("placement", unreal.FluidEmitterPlacement.VOLUME_FACE)
e.set_editor_property("face", unreal.FluidVolumeFace.NEG_X)
e.set_editor_property("face_size", unreal.Vector2D(0.38, 0.35))
e.set_editor_property("face_offset", unreal.Vector2D(0.0, -1.0))
e.set_editor_property("speed", 10.0)
e.set_editor_property("fade_in_time", 1.0)
e.set_editor_property("relative_location", V(-BX + 2.0, 0, 0))
F.box("River_HeadWall", (-BX - 6.0, 0.0, -BZ / 2.0 - 1.0), (6.0, BY + 40.0, BZ / 2.0 + 4.0), (0, 0, 0), "slabs", FD)
for i, (y, z, s) in enumerate([(-16.0, 2.0, 9.0), (14.0, 1.0, 8.0), (-2.0, 5.0, 7.0), (26.0, 2.0, 6.0), (-28.0, 1.0, 6.0), (6.0, 8.0, 5.0)]):
    rock("River_SpringRock%d" % i, F.pos(-BX - 3.0, y, z), V(s * 2 * F.s / 100.0, s * 1.6 * F.s / 100.0, s * 1.4 * F.s / 100.0), F.rotw(0, i * 33.0, 0), "rock", FD, i)
F.box("River_FootWall", (BX + 8.0, 0.0, -BZ / 2.0 - 1.0), (8.0, BY + 40.0, BZ / 2.0 + 4.0), (0, 0, 0), "slabs", FD)
F.box("River_Culvert", (BX + 0.2, 0.0, -BZ + 5.0), (0.4, BED_HW + 5.0, 6.0), (0, 0, 0), "dark", FD)
F.box("River_BridgeDeck", (BX - 6.0, 0.0, BANK_TOP + 2.0), (6.0, BY + 14.0, 1.0), (0, 0, 0), "wood", FD)
for side, sgn in (("L", -1), ("R", 1)):
    F.box("River_BridgeRail" + side, (BX - 6.0 + sgn * 5.0, 0.0, BANK_TOP + 6.0), (0.5, BY + 14.0, 0.6), (0, 0, 0), "wood", FD)
    for k in range(5):
        F.box("River_BridgePost%s%d" % (side, k), (BX - 6.0 + sgn * 5.0, -BY - 12.0 + k * (2 * BY + 24.0) / 4.0, BANK_TOP + 4.5), (0.6, 0.6, 2.5), (0, 0, 0), "wood", FD)
sign("Sign_River", (1000.0, 540.0), 180.0, "RIVER",
     ["Preset: Blue Water (+ Flow Ripples)", "Volume Face emitter (-X face) = spring",
      "Weir = box collider, Open Face +X = outflow", "Banks = rolled box colliders, rocks = spheres",
      "Riverbed tilted 0.75 deg, Scale Everything x4"], FD)
created.append(("River_BlueWater", a))

# ================================== 3. LAKE (Blue Water + waves) ==================================================
F = frame_of(AREA_LAKE); FD = "DemoGym/3_Lake"
a, sp = spawn_volume("Lake_Waves", F, FP.BLUE_WATER, AREA_LAKE["box"], FD)
BX, BY, BZ = AREA_LAKE["box"]
BEACH_X0 = -20.0           # the beach starts on the floor here and rises towards -X
BEACH_TOP = 2.0
bslope = (BEACH_TOP + BZ) / (BX + BEACH_X0)
bc, bext, bpitch = slab_along((-BX - 10.0, BEACH_TOP + 10.0 * bslope), (BEACH_X0, -BZ), 14.0, BY + 4.0)
box_collider(a, "Collider_Beach", (bc[0], 0.0, bc[1]), bext, (bpitch, 0, 0))
F.box("Lake_Beach", (bc[0], 0.0, bc[1] + 0.2), (bext[0], BY + 0.5, bext[2]), (bpitch, 0, 0), "sand", FD)
F.box("Lake_Floor", ((BEACH_X0 + BX) / 2.0, 0.0, -BZ - 2.0), ((BX - BEACH_X0) / 2.0 + 8.0, BY + 0.5, 2.0), (0, 0, 0), "sand", FD)
for side, sgn in (("L", -1), ("R", 1)):
    F.box("Lake_Quay" + side, (0.0, sgn * (BY + 4.0), -BZ / 2.0 + 2.0), (BX + 8.0, 4.0, BZ / 2.0 + 4.0), (0, 0, 0), "stone", FD)
F.box("Lake_QuayEnd", (BX + 4.0, 0.0, -BZ / 2.0 + 2.0), (4.0, BY + 8.0, BZ / 2.0 + 4.0), (0, 0, 0), "stone", FD)
PIER_Y = 34.0
F.box("Lake_PierDeck", (-35.0, PIER_Y, 5.0), (50.0, 6.0, 0.6), (0, 0, 0), "wood", FD)
for i, x in enumerate([-50.0, -25.0, 0.0]):
    for sgn in (-1, 1):
        k = "%d%s" % (i, "L" if sgn < 0 else "R")
        capsule_collider(a, "Collider_Pile" + k, (x, PIER_Y + sgn * 5.0, -BZ / 2.0 + 2.0), 1.2, BZ / 2.0 + 4.0)
        mesh("Lake_Pile" + k, CYL, F.pos(x, PIER_Y + sgn * 5.0, -BZ / 2.0 + 2.0), V(2.9 * F.s / 100.0, 2.9 * F.s / 100.0, (BZ + 8.0) * F.s / 100.0), F.rotw(), "darkwood", FD)
# rocks stand well out of the water (a rock top just under the surface reads as a glass ball)
for i, (x, y, z, r) in enumerate([(35.0, -32.0, -4.0, 7.0), (12.0, -46.0, -3.5, 5.0)]):
    sphere_collider(a, "Collider_Rock%d" % i, (x, y, z), r)
    rock("Lake_Rock%d" % i, F.pos(x, y, z), V(r * 2.3 * F.s / 100.0, r * 2.3 * F.s / 100.0, r * 2.2 * F.s / 100.0), F.rotw(0, 20.0 * i, 0), "rock", FD, i)
n = spawn_grid(sp, (BEACH_X0 + 1.0, -BY + 1.0, -BZ + 0.5), (BX - 1.0, BY - 1.0, -1.5))
sp("max_particles", 0)
wm = vc(a).get_editor_property("wave_maker")
wm.set_editor_property("enabled", True)
wm.set_editor_property("face", unreal.FluidVolumeFace.POS_X)
wm.set_editor_property("stroke", 5.0)
wm.set_editor_property("period", 2.2)
wm.set_editor_property("irregularity", 0.35)
wm.set_editor_property("start_up_time", 3.0)
sp("wave_maker", wm)
look = vc(a).get_editor_property("look")
wv = look.get_editor_property("waves")
wv.set_editor_property("enabled", True)
wv.set_editor_property("amplitude", 0.35)
wv.set_editor_property("wavelength", 16.0)
wv.set_editor_property("speed", 1.0)
wv.set_editor_property("direction", 180.0)
wv.set_editor_property("choppiness", 0.45)
look.set_editor_property("waves", wv)
sp("look", look)
sp("preset", FP.CUSTOM)   # Blue Water + waves: Custom, so loading the level keeps the edited Look
p("lake spawn %d" % n)
sign("Sign_Lake", (20.0, 620.0), 180.0, "LAKE / SEA",
     ["Blue Water + Gerstner surface waves (Look)", "Wave Maker: +X face, stroke 5, period 2.2 s",
      "Beach = tilted box collider", "Pier piles = capsules, rocks = spheres", "Scale Everything x4"], FD)
created.append(("Lake_Waves", a))

# ================================== 4. BATHROOM (Water) ============================================================
FD = "DemoGym/4_Bathroom"
F = frame_of(AREA_SHOWER)
a, sp = spawn_volume("Shower_Water", F, FP.WATER, AREA_SHOWER["box"], FD)
BX, BY, BZ = AREA_SHOWER["box"]
sp("start_empty", True)
sp("max_particles", 1100)   # caps the water on the floor: the tray never overflows
set_dmap(a, sp, SHOWER_DMAP)
nozzle(a, "Emitter_ShowerHead", (-3.0, 0.0, BZ - 6.0), (PD * 90.0, 0, 0), 2.6, 320.0, 16.0, 9.0, 0.15, 0.3)
sink(a, "Sink_FloorDrain", (0.0, 0.0, -BZ), radius=5.0)
sink(a, "Sink_TrayFilm", (0.0, 0.0, -BZ), ext=(BX, BY, 1.0))   # a flat tray never leads water to a small drain: the whole floor drains
S_ = F.s
F.box("Shower_Tray", (0.0, 0.0, -BZ - 1.0), (BX + 1.0, BY + 1.0, 1.0), (0, 0, 0), "ceramic", FD)
F.box("Shower_TrayLip", (-BX - 0.5, 0.0, -BZ + 0.4), (0.5, BY + 1.0, 0.6), (0, 0, 0), "ceramic", FD)
F.box("Shower_DrainGrate", (BX - 2.0, 0.0, -BZ + 0.02), (1.2, BY - 1.0, 0.05), (0, 0, 0), "chrome", FD)
mesh("Shower_Drain", CYL, F.pos(0.0, 0.0, -BZ + 0.02), V(0.24, 0.24, 0.01), F.rotw(), "chrome", FD)
mesh("Shower_Pipe", CYL, F.pos(BX + 0.8, 0.0, BZ - 30.0), V(0.05, 0.05, 1.5), F.rotw(), "chrome", FD)
mesh("Shower_Arm", CYL, F.pos((BX - 3.0) / 2.0, 0.0, BZ - 3.0), V(0.04, 0.04, (BX + 3.0) * S_ / 100.0), F.rotw(-PD * 90.0, 0, 0), "chrome", FD)
mesh("Shower_Head", CYL, F.pos(-3.0, 0.0, BZ - 4.5), V(0.22, 0.22, 0.04), F.rotw(), "chrome", FD)
mesh("Shower_Valve", CYL, F.pos(BX + 0.5, 0.0, -BZ + 44.0), V(0.12, 0.12, 0.05), F.rotw(-PD * 90.0, 0, 0), "chrome", FD)
created.append(("Shower_Water", a))

F2 = frame_of(AREA_BASIN)
a2, sp2 = spawn_volume("Basin_Water", F2, FP.WATER, AREA_BASIN["box"], FD)
BX2, BY2, BZ2 = AREA_BASIN["box"]
RIM = -1.0                 # basin rim height (local); the box above it only holds the tap stream
n = spawn_grid(sp2, (-BX2 + 0.5, -BY2 + 0.5, -BZ2 + 0.3), (BX2 - 0.5, BY2 - 0.5, -BZ2 + 2.5))
sp2("max_particles", 480)   # about what fills the basin to 1 cm under the rim: it can never overflow
set_dmap(a2, sp2, BASIN_DMAP)
nozzle(a2, "Emitter_Tap", (BX2 - 4.0, 0.0, BZ2 - 3.0), (PD * 90.0, 0, 0), 1.2, 90.0, 6.0, 0.0, 0.0, 0.5)
sink(a2, "Sink_Plughole", (0.0, 0.0, -BZ2), radius=2.5)
for side, sgn in (("L", -1), ("R", 1)):
    F2.box("Basin_Side" + side, (0.0, sgn * (BY2 + 1.0), (RIM - BZ2) / 2.0), (BX2 + 2.0, 1.0, (RIM + BZ2) / 2.0), (0, 0, 0), "ceramic", FD)
F2.box("Basin_Front", (-BX2 - 1.0, 0.0, (RIM - BZ2) / 2.0), (1.0, BY2, (RIM + BZ2) / 2.0), (0, 0, 0), "ceramic", FD)
F2.box("Basin_Back", (BX2 + 1.0, 0.0, (RIM - BZ2) / 2.0), (1.0, BY2, (RIM + BZ2) / 2.0), (0, 0, 0), "ceramic", FD)
F2.box("Basin_Bottom", (0.0, 0.0, -BZ2 - 1.0), (BX2 + 2.0, BY2 + 2.0, 1.0), (0, 0, 0), "ceramic", FD)
mesh("Basin_Plug", CYL, F2.pos(0.0, 0.0, -BZ2 + 0.02), V(0.07, 0.07, 0.01), F2.rotw(), "chrome", FD)
mesh("Basin_TapPost", CYL, F2.pos(BX2 + 1.5, 0.0, (RIM + BZ2) / 2.0 + 1.0), V(0.05, 0.05, (BZ2 - RIM + 2.0) * F2.s / 100.0), F2.rotw(), "chrome", FD)
mesh("Basin_TapSpout", CYL, F2.pos(BX2 - 1.0, 0.0, BZ2 - 1.8), V(0.035, 0.035, 0.13), F2.rotw(-PD * 90.0, 0, 0), "chrome", FD)
created.append(("Basin_Water", a2))
# room: floor, back wall (+X), side wall (-Y), partition between the shower and the basin, vanity, lamp
RX0, RX1, RY0, RY1 = 100.0, 300.0, -910.0, -500.0
mesh("Bathroom_Floor", CUBE, V((RX0 + RX1) / 2, (RY0 + RY1) / 2, 1.0), V((RX1 - RX0) / 100.0, (RY1 - RY0) / 100.0, 0.02), R(), "floor", FD)
mesh("Bathroom_BackWall", CUBE, V(RX1 + 5, (RY0 + RY1) / 2, 130.0), V(0.1, (RY1 - RY0 + 20) / 100.0, 2.6), R(), "tile", FD)
mesh("Bathroom_SideWall", CUBE, V((RX0 + RX1) / 2 + 5, RY0 - 5, 130.0), V((RX1 - RX0 + 10) / 100.0, 0.1, 2.6), R(), "tileblue", FD)
mesh("Bathroom_Partition", CUBE, V(250.0, -810.0, 105.0), V(1.1, 0.06, 2.1), R(), "tileblue", FD)
vb = AREA_BASIN["loc"]; vtop = vb[2] - BZ2 * F2.s - 2.0 * F2.s
mesh("Bathroom_Vanity", CUBE, V(vb[0] + 2.0, vb[1], vtop / 2.0), V(0.6, 0.8, vtop / 100.0), R(), "wood", FD)
# mirror and shelf over the basin, towel on the partition, toilet, bath mat, plant
mesh("Bathroom_MirrorFrame", CUBE, V(RX1 - 1.5, vb[1], 180.0), V(0.03, 0.62, 0.82), R(), "darkwood", FD)
mesh("Bathroom_Mirror", CUBE, V(RX1 - 3.2, vb[1], 180.0), V(0.01, 0.56, 0.76), R(), "mirror", FD)
mesh("Bathroom_Shelf", CUBE, V(RX1 - 7.0, vb[1], 136.0), V(0.12, 0.5, 0.02), R(), "ceramic", FD)
mesh("Bathroom_TowelRail", CYL, V(250.0, -803.0, 152.0), V(0.02, 0.02, 0.55), R(90.0, 0, 0), "chrome", FD)
mesh("Bathroom_Towel", CUBE, V(250.0, -802.0, 128.0), V(0.42, 0.025, 0.5), R(), "towel", FD)
TX, TY = 262.0, -555.0
mesh("Bathroom_ToiletBowl", CYL, V(TX, TY, 19.0), V(0.48, 0.38, 0.38), R(), "ceramic", FD)
mesh("Bathroom_ToiletSeat", CYL, V(TX - 2.0, TY, 39.0), V(0.5, 0.4, 0.03), R(), "ceramic", FD)
mesh("Bathroom_ToiletTank", CUBE, V(RX1 - 10.0, TY, 62.0), V(0.18, 0.42, 0.4), R(), "ceramic", FD)
mesh("Bathroom_ToiletButton", CYL, V(RX1 - 10.0, TY, 82.5), V(0.06, 0.06, 0.01), R(), "chrome", FD)
mesh("Bathroom_BathMat", CUBE, V(185.0, -855.0, 2.4), V(0.5, 0.8, 0.012), R(), "towel", FD, shadow=False)
mesh("Bathroom_PlantPot", CYL, V(125.0, -535.0, 20.0), V(0.3, 0.3, 0.4), R(), "clay", FD)
rock("Bathroom_Plant", V(125.0, -535.0, 55.0), V(0.34, 0.34, 0.42), R(), "leaf", FD, 1)
mesh("Bathroom_Lamp", CYL, V(240.0, -700.0, 258.0), V(0.3, 0.3, 0.04), R(), "ceramic", FD)
lamp = sub.spawn_actor_from_class(unreal.RectLight, V(240.0, -700.0, 250.0), R(-90, 0, 0))
lamp.set_actor_label("Bathroom_CeilingLight"); lamp.set_folder_path(FD)
lamp.rect_light_component.set_editor_property("intensity", 4.0)
lamp.rect_light_component.set_editor_property("attenuation_radius", 500.0)
sign("Sign_Bathroom", (20.0, -420.0), 180.0, "BATHROOM",
     ["Preset: Water", "Shower: nozzle 320/s, spread 9 deg -> tray drains (sinks)",
      "Basin: tap 90/s -> plughole (sphere sink)", "Max Particles caps the water: no overflow",
      "Scale Everything x2.5 / x2"], FD)

# ------------------------------------------------------------------------------------------------------------------
# Ground (thick slabs with holes for the river trench and the lake), scenery
# ------------------------------------------------------------------------------------------------------------------
def holes_world():
    out = []
    for A, x0, x1, y0, y1 in ((AREA_RIVER, -AREA_RIVER["box"][0] - 14.0, AREA_RIVER["box"][0] + 16.0, -AREA_RIVER["box"][1] - 40.0, AREA_RIVER["box"][1] + 40.0),
                              (AREA_LAKE, -AREA_LAKE["box"][0] - 3.0, AREA_LAKE["box"][0] + 8.0, -AREA_LAKE["box"][1] - 8.0, AREA_LAKE["box"][1] + 8.0)):
        Fr = frame_of(A)
        pts = [Fr.pos(x, y, 0) for x in (x0, x1) for y in (y0, y1)]
        out.append((min(q.x for q in pts), max(q.x for q in pts), min(q.y for q in pts), max(q.y for q in pts)))
    return out
G = (-2400.0, 4400.0, -3200.0, 3200.0)
H = holes_world()
xs = sorted(set([G[0], G[1]] + [h[0] for h in H] + [h[1] for h in H]))
k = 0
for i in range(len(xs) - 1):
    x0, x1 = xs[i], xs[i + 1]
    if x1 - x0 < 1: continue
    cut = sorted([(h[2], h[3]) for h in H if h[0] <= x0 + 0.5 and h[1] >= x1 - 0.5])
    y = G[2]; spans = []
    for (y0, y1) in cut:
        if y0 > y: spans.append((y, y0))
        y = max(y, y1)
    if y < G[3]: spans.append((y, G[3]))
    for (y0, y1) in spans:
        mesh("Ground_%02d" % k, CUBE, V((x0 + x1) / 2, (y0 + y1) / 2, GROUND_Z - 60.0), V((x1 - x0) / 100.0, (y1 - y0) / 100.0, 1.2), R(), "grass", "DemoGym/Ground", shadow=False, solid=True)
        k += 1
mesh("Ground_Under", CUBE, V((G[0] + G[1]) / 2, (G[2] + G[3]) / 2, GROUND_Z - 200.0), V((G[1] - G[0]) / 100.0, (G[3] - G[2]) / 100.0, 0.5), R(), "earth", "DemoGym/Ground", shadow=False, solid=True)
mesh("Plaza", CYL, V(-750.0, 0.0, GROUND_Z), V(4.0, 4.0, 0.04), R(), "stone", "DemoGym/Ground", shadow=False)
for i, (x, y, h) in enumerate([(-300.0, -1500.0, 420.0), (-500.0, 650.0, 380.0), (950.0, 1450.0, 450.0), (1350.0, 1350.0, 360.0), (2250.0, 450.0, 520.0),
                               (2500.0, 1250.0, 480.0), (2800.0, 450.0, 460.0), (-200.0, 1650.0, 400.0), (1800.0, 1500.0, 500.0), (-700.0, -1100.0, 420.0),
                               (3300.0, -1900.0, 520.0), (3400.0, 900.0, 480.0), (-1100.0, 900.0, 430.0), (-1200.0, -700.0, 400.0), (200.0, -1700.0, 470.0)]):
    tree("Tree_%02d" % i, x, y, h)
for i, (x, y, z, sx, sy, sz, yaw) in enumerate([(380.0, -1500.0, 0.0, 1.4, 1.0, 0.8, 20.0), (3000.0, -300.0, 20.0, 3.0, 2.2, 1.6, 50.0),
                                                 (2900.0, 1700.0, 0.0, 2.2, 1.8, 1.2, 10.0), (-300.0, 1300.0, 0.0, 1.6, 1.2, 0.8, 70.0),
                                                 (1150.0, 1250.0, 0.0, 1.2, 1.0, 0.7, 30.0), (-450.0, -350.0, -10.0, 0.9, 0.7, 0.5, 15.0)]):
    boulder("Boulder_%02d" % i, x, y, z, sx, sy, sz, yaw)

# ------------------------------------------------------------------------------------------------------------------
# Sky and light: sky atmosphere, afternoon sun, real-time sky light, height fog, clouds, post process
# ------------------------------------------------------------------------------------------------------------------
LD = "DemoGym/Lighting"
sky = sub.spawn_actor_from_class(unreal.SkyAtmosphere, V(0, 0, 0)); sky.set_actor_label("SkyAtmosphere"); sky.set_folder_path(LD)
sun = sub.spawn_actor_from_class(unreal.DirectionalLight, V(0, 0, 600), R(-32.0, 35.0, 0))
sun.set_actor_label("Sun"); sun.set_folder_path(LD)
lc = sun.light_component
lc.set_editor_property("mobility", unreal.ComponentMobility.MOVABLE)
lc.set_editor_property("intensity", 9.0)
lc.set_editor_property("light_color", unreal.Color(r=255, g=236, b=212, a=255))
lc.set_editor_property("atmosphere_sun_light", True)
lc.set_editor_property("cast_shadows", True)
sl = sub.spawn_actor_from_class(unreal.SkyLight, V(0, 0, 500)); sl.set_actor_label("SkyLight"); sl.set_folder_path(LD)
slc = sl.light_component
slc.set_editor_property("mobility", unreal.ComponentMobility.MOVABLE)
slc.set_editor_property("real_time_capture", True)
slc.set_editor_property("intensity", 1.0)
fog = sub.spawn_actor_from_class(unreal.ExponentialHeightFog, V(0, 0, -50)); fog.set_actor_label("HeightFog"); fog.set_folder_path(LD)
fc = fog.component
fc.set_editor_property("fog_density", 0.012)
fc.set_editor_property("fog_height_falloff", 0.15)
fc.set_editor_property("fog_inscattering_luminance", unreal.LinearColor(0.45, 0.55, 0.7, 1.0))
cl = sub.spawn_actor_from_class(unreal.VolumetricCloud, V(0, 0, 0)); cl.set_actor_label("VolumetricCloud"); cl.set_folder_path(LD)
ppv = sub.spawn_actor_from_class(unreal.PostProcessVolume, V(0, 0, 200)); ppv.set_actor_label("PostProcess"); ppv.set_folder_path(LD)
ppv.set_editor_property("unbound", True)
s = ppv.get_editor_property("settings")
def ov(name, val):
    s.set_editor_property("override_" + name, True); s.set_editor_property(name, val)
ov("auto_exposure_method", unreal.AutoExposureMethod.AEM_HISTOGRAM)
ov("auto_exposure_min_brightness", 1.0)
ov("auto_exposure_max_brightness", 1.0)
ov("auto_exposure_bias", 0.0)
ov("bloom_intensity", 0.4)
ov("dynamic_global_illumination_method", unreal.DynamicGlobalIlluminationMethod.LUMEN)
ov("reflection_method", unreal.ReflectionMethod.LUMEN)
ov("vignette_intensity", 0.25)
ppv.set_editor_property("settings", s)

# ------------------------------------------------------------------------------------------------------------------
# Player start + cameras (overview and one close-up per area: Set View Target with Blend, or screenshots)
# ------------------------------------------------------------------------------------------------------------------
CD = "DemoGym/Cameras"
CAMS = {
    "Overview": ((-950.0, 0.0, 750.0), -26.0, 0.0),
    "Volcano":  ((150.0, -480.0, 430.0), -13.0, -30.0),
    "Foundry":  ((470.0, -430.0, 200.0), -36.0, 0.0),
    "River":    ((950.0, 620.0, 300.0), -22.0, 15.0),
    "Lake":     ((-120.0, 1000.0, 380.0), -30.0, -8.0),
    "Bathroom": ((-90.0, -705.0, 190.0), -10.0, 0.0),
}
loc, pitch, yaw = CAMS["Overview"]
ps = sub.spawn_actor_from_class(unreal.PlayerStart, V(*loc), R(pitch, yaw, 0)); ps.set_actor_label("PlayerStart"); ps.set_folder_path(CD)
for name, (loc, pitch, yaw) in CAMS.items():
    cam = sub.spawn_actor_from_class(unreal.CameraActor, V(*loc), R(pitch, yaw, 0))
    cam.set_actor_label("Camera_" + name); cam.set_folder_path(CD)
    cam.camera_component.set_editor_property("field_of_view", 80.0)

# ------------------------------------------------------------------------------------------------------------------
for lbl, a in created:
    c = vc(a)
    total = c.get_editor_property("num_particles_x") * c.get_editor_property("num_particles_y") * c.get_editor_property("num_particles_z")
    comps = [x.get_name() for x in a.get_components_by_class(unreal.SceneComponent) if x.get_name().startswith(("Emitter_", "Sink_", "Collider_"))]
    p("CHECK %s preset=%s spawn=%d empty=%s max=%d scale=%.1f components=%s" % (lbl, c.get_editor_property("preset"), total,
      c.get_editor_property("start_empty"), c.get_editor_property("max_particles"), a.get_actor_scale3d().x, comps))
    c.modify()
ok = unreal.EditorLoadingAndSavingUtils.save_map(world, MAP)
p("saved %s" % ok)
