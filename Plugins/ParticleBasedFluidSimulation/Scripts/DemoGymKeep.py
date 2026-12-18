"""
DemoGymKeep.py - keeps only some fluid volumes of /Game/DemoGym in a running game, to time one area (B-041).

Used by AtlasBench.ps1 for the "demogym:<label>[+<label>]" scenes:
  UnrealEditor-Cmd.exe fluid_simulation.uproject /Game/DemoGym -game ... -AtlasBench=showcase -AtlasBenchWarmup=900
      -EnablePlugins=PythonScriptPlugin -ExecCmds="py <this file> Lava_Volcano+MoltenGold_Pour"
A few frames after the start it destroys every actor with a fluid volume whose label is not in the list. The benchmark
frames its camera on the remaining volumes when the warm-up ends, so the capture sees only the kept area.
"""
import unreal, sys

KEEP = set(sys.argv[1].split("+")) if len(sys.argv) > 1 else set()
state = {"frame": 0}

def tick(dt):
    state["frame"] += 1
    if state["frame"] != 20:
        return
    w = unreal.find_object(None, "/Game/DemoGym.DemoGym")
    kept = []
    for a in unreal.GameplayStatics.get_all_actors_of_class(w, unreal.Actor):
        if a.get_component_by_class(unreal.FluidBoundingVolumeComponent):
            if a.get_actor_label() in KEEP:
                kept.append(a.get_actor_label())
            else:
                a.destroy_actor()
    unreal.log("ATLASKEEP kept %s" % kept)
    unreal.unregister_slate_post_tick_callback(handle)

handle = unreal.register_slate_post_tick_callback(tick)
