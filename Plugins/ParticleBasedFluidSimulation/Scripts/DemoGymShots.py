"""
DemoGymShots.py - in-game screenshot / stats driver for /Game/DemoGym (see Docs/ContentPipeline.md).

Runs inside `UnrealEditor.exe ... /Game/DemoGym -game -RenderOffscreen -ExecCmds="py <this file>"` (DemoGymShots.ps1 does
that). It reads DemoGymShots.json next to this file (or the .json given as the first script argument): {"shots": [[frame, cmd], ...], "quit": frame}. Commands:
  view:<CameraActor label>     view through a placed camera (Camera_Overview, Camera_Volcano, ...)
  cam:x,y,z,pitch,yaw          move a camera (reuses the Camera_Foundry actor) and view through it
  stats                        log alive / capacity / sleeping per fluid volume ("ATLASSHOT f<frame> ...")
  diag                         log emitters / sinks / bounds of every fluid volume with world location and scale
  anything else                console command (HighResShot 1600x900, shot showui, Atlas.Debug 1, stat gpu ...)
Stats are also logged every 300 frames. With -benchmark -fps=60 one frame is exactly 1/60 s of simulation.
"""
import unreal, json, os, sys

# Shot list: the first script argument (py DemoGymShots.py <list.json>), else DemoGymShots.json next to this file.
_default = os.path.join(unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_plugins_dir()),
                        "ParticleBasedFluidSimulation", "Scripts", "DemoGymShots.json")
CFG = json.load(open(sys.argv[1] if len(sys.argv) > 1 and sys.argv[1].endswith(".json") else _default))
state = {"frame": 0}

def world():
    return unreal.find_object(None, "/Game/DemoGym.DemoGym")

def volumes(w):
    for a in unreal.GameplayStatics.get_all_actors_of_class(w, unreal.Actor):
        c = a.get_component_by_class(unreal.FluidBoundingVolumeComponent)
        if c:
            yield a, c

def stats(w):
    for a, c in volumes(w):
        look = c.get_editor_property("look")
        unreal.log("ATLASSHOT f%d %s alive=%d cap=%d sleeping=%s preset=%s shading=%s" % (state["frame"], a.get_actor_label(), c.get_gpu_alive_particle_count(),
                   c.get_particle_capacity(), c.is_fluid_sleeping(), c.get_editor_property("preset"), look.get_editor_property("shading_model")))

def diag(w):
    for a, _ in volumes(w):
        unreal.log("ATLASDIAG %s" % a.get_actor_label())
        for c in a.get_components_by_class(unreal.SceneComponent):
            if not c.get_name().startswith(("Sink_", "Emitter_", "Collider_", "Bounds", "FluidBounding")):
                continue
            extra = ""
            if isinstance(c, unreal.FluidSinkComponent):
                extra = "enabled=%s active=%s shape=%s r=%s ext=%s" % (c.get_editor_property("enabled"), c.is_active(), c.get_editor_property("shape"),
                                                                     c.get_editor_property("radius"), c.get_editor_property("box_extent"))
            par = c.get_attach_parent()
            if isinstance(c, unreal.BoxComponent):
                extra += " box=%s" % c.get_scaled_box_extent()
            unreal.log("ATLASDIAG   %s par=%s wloc=%s wrot=%s wscale=%s %s" % (c.get_name(), par.get_name() if par else None, c.get_world_location(),
                                                                       c.get_world_rotation(), c.get_world_scale(), extra))
    for a in unreal.GameplayStatics.get_all_actors_of_class(w, unreal.StaticMeshActor):
        if a.get_actor_label() in ("Lava_ChannelBed", "Lava_LeveeL"):
            unreal.log("ATLASDIAG mesh %s loc=%s rot=%s scale=%s" % (a.get_actor_label(), a.get_actor_location(), a.get_actor_rotation(), a.get_actor_scale3d()))

def do(cmd):
    w = world()
    pc = unreal.GameplayStatics.get_player_controller(w, 0)
    if cmd.startswith("view:"):
        for a in unreal.GameplayStatics.get_all_actors_of_class(w, unreal.CameraActor):
            if a.get_actor_label() == cmd[5:]:
                pc.set_view_target_with_blend(a)
                return
        unreal.log_warning("ATLASSHOT no camera " + cmd[5:])
    elif cmd.startswith("cam:"):
        x, y, z, pitch, yaw = [float(v) for v in cmd[4:].split(",")]
        cam = state.get("tmpcam")
        if cam is None:
            for c in unreal.GameplayStatics.get_all_actors_of_class(w, unreal.CameraActor):
                if c.get_actor_label() == "Camera_Foundry":
                    cam = c
            state["tmpcam"] = cam
        cam.set_actor_location_and_rotation(unreal.Vector(x, y, z), unreal.Rotator(roll=0, pitch=pitch, yaw=yaw), False, True)
        pc.set_view_target_with_blend(cam)
    elif cmd == "diag":
        diag(w)
    elif cmd == "stats":
        stats(w)
    else:
        unreal.SystemLibrary.execute_console_command(w, cmd)

def tick(dt):
    f = state["frame"]; state["frame"] = f + 1
    for fr, cmd in CFG["shots"]:
        if fr == f:
            unreal.log("ATLASSHOT frame %d cmd %s" % (f, cmd))
            do(cmd)
    if f % 300 == 0 and f > 0:
        stats(world())
    if f == CFG["quit"]:
        do("quit")

unreal.register_slate_post_tick_callback(tick)
unreal.log("ATLASSHOT registered")
