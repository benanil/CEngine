
import bpy
import os
import re

# ============================================================
# CONFIGURATION
# ============================================================
ANIMATION_FOLDER = r"C:\UploadFolder"

# Leave empty to use the selected character's armature.
# You can also specify an exact armature object name.
TARGET_ARMATURE_NAME = ""

# Keep imported animations on separate, muted tracks.
# Unmute a track in the NLA editor to preview that animation.
MUTE_IMPORTED_TRACKS = True

# Preserve an existing active action as a muted NLA track.
PRESERVE_EXISTING_ACTION = False

# Make imported animations in-place.
IN_PLACE = True

# Armature object coordinates: X/Y are horizontal, Z is vertical.
OBJECT_HORIZONTAL_AXES = (0, 1)

# Root/Hips bone local coordinates:
# Typically local X/Z are horizontal and local Y is vertical.
BONE_HORIZONTAL_AXES = (0, 2)

NLA_START_FRAME = 1


# ============================================================
# HELPERS
# ============================================================
def normalize_action_bone_names(action, slot=None):
    renamed = 0

    for fc in get_action_curves(action, slot):
        path = fc.data_path

        if 'pose.bones["mixamorig:' in path:
            fc.data_path = path.replace(
                'pose.bones["mixamorig:',
                'pose.bones["'
            )
            renamed += 1

    return renamed

def normalize_armature_bones(armature):
    renamed = 0

    for bone in armature.data.bones:
        if bone.name.startswith("mixamorig:"):
            bone.name = bone.name[len("mixamorig:"):]
            renamed += 1

    print("Normalized armature bones:", renamed)
    return renamed

def get_target_armature():
    if TARGET_ARMATURE_NAME:
        obj = bpy.data.objects.get(TARGET_ARMATURE_NAME)
        if obj and obj.type == 'ARMATURE':
            return obj
        raise RuntimeError("Target armature not found: " + TARGET_ARMATURE_NAME)

    active = bpy.context.view_layer.objects.active

    if active:
        if active.type == 'ARMATURE':
            return active

        arm = active.find_armature()
        if arm:
            return arm

        parent = active.parent
        while parent:
            if parent.type == 'ARMATURE':
                return parent
            parent = parent.parent

    for obj in bpy.context.selected_objects:
        if obj.type == 'ARMATURE':
            return obj

        arm = obj.find_armature()
        if arm:
            return arm

    raise RuntimeError(
        "Select your character or its armature before running this script."
    )


def clean_name(name):
    name = os.path.splitext(name)[0]
    name = re.sub(r'[\\/:*?"<>|]', '_', name)
    return name.strip()


def get_action_curves(action, slot=None):
    """
    Supports Blender 5.x slotted actions and older Blender versions.
    """
    if hasattr(action, "layers"):
        slots = action.slots

        if not slot and len(slots):
            slot = slots[0]

        if slot:
            for layer in action.layers:
                for action_strip in layer.strips:
                    bag = action_strip.channelbag(slot)
                    if bag:
                        yield from bag.fcurves
        return

    # Blender 4.3 and older.
    yield from action.fcurves


def make_curve_constant(fcurve):
    """
    Keeps the first keyed value and removes all animated displacement.
    """
    points = fcurve.keyframe_points

    if not points:
        return

    first = min(points, key=lambda p: p.co.x)
    value = first.co.y

    for point in points:
        point.co.y = value
        point.handle_left.y = value
        point.handle_right.y = value
        point.interpolation = 'LINEAR'

    fcurve.update()


def is_root_bone(data_path):
    match = re.search(r'pose\.bones\["([^"]+)"\]', data_path)

    if not match:
        return False

    name = match.group(1).split(":")[-1].lower()
    name = re.sub(r'[^a-z0-9]', '', name)

    return name in ("hips", "root", "pelvis")


def make_in_place(action, slot):
    """
    Removes horizontal displacement from the armature object
    and root/hips bones, preserving their initial positions.
    """
    modified = 0

    for fc in get_action_curves(action, slot):

        if fc.data_path == "location":
            if fc.array_index in OBJECT_HORIZONTAL_AXES:
                make_curve_constant(fc)
                modified += 1

        elif fc.data_path.endswith(".location") and is_root_bone(fc.data_path):
            if fc.array_index in BONE_HORIZONTAL_AXES:
                make_curve_constant(fc)
                modified += 1

    return modified


def add_nla_track(armature, action, name, mute=False, slot=None):
    anim = armature.animation_data_create()

    track = anim.nla_tracks.new()
    track.name = name

    strip = track.strips.new(
        name,
        NLA_START_FRAME,
        action
    )

    strip.name = name
    strip.blend_type = 'REPLACE'
    strip.extrapolation = 'NOTHING'
    strip.influence = 1.0

    # Explicitly preserve the imported action's slot.
    if slot and hasattr(strip, "action_slot"):
        strip.action = action
        strip.action_slot = slot

    track.mute = mute

    return track


def remove_imported_objects(objects):
    for obj in objects:
        data = obj.data if obj.type in {
            'MESH', 'ARMATURE', 'CURVE', 'CAMERA', 'LIGHT'
        } else None

        bpy.data.objects.remove(obj, do_unlink=True)

        if data and data.users == 0:
            collection = {
                'MESH': bpy.data.meshes,
                'ARMATURE': bpy.data.armatures,
                'CURVE': bpy.data.curves,
                'CAMERA': bpy.data.cameras,
                'LIGHT': bpy.data.lights,
            }.get(data.bl_rna.identifier)

            if collection:
                collection.remove(data)


# ============================================================
# IMPORT
# ============================================================

def import_animations():

    if not os.path.isdir(ANIMATION_FOLDER):
        raise RuntimeError("Animation folder does not exist.")

    target = get_target_armature()
    normalize_armature_bones(target)
    print("\nTarget armature:", target.name)

    anim = target.animation_data_create()

    # Preserve the character's existing action.
    if PRESERVE_EXISTING_ACTION and anim.action:
        previous = anim.action
        previous_slot = getattr(anim, "action_slot", None)

        add_nla_track(
            target,
            previous,
            "Previous - " + previous.name,
            mute=True,
            slot=previous_slot
        )

        anim.action = None

        if hasattr(anim, "action_slot"):
            anim.action_slot = None

        print("Preserved existing action:", previous.name)

    files = sorted(
        f for f in os.listdir(ANIMATION_FOLDER)
        if f.lower().endswith(".fbx")
    )

    if not files:
        print("No FBX files found.")
        return

    imported = 0
    failed = 0

    for filename in files:

        filepath = os.path.join(ANIMATION_FOLDER, filename)
        name = clean_name(filename)

        print("\nImporting:", filename)

        previous_objects = set(bpy.data.objects)
        previous_actions = set(bpy.data.actions)

        try:
            bpy.ops.import_scene.fbx(
                filepath=filepath,
                use_anim=True,
                use_image_search=False,
                use_custom_props=False,
                ignore_leaf_bones=True,
                automatic_bone_orientation=False
            )

            new_objects = set(bpy.data.objects) - previous_objects
            new_actions = set(bpy.data.actions) - previous_actions

            source_armatures = [
                obj for obj in new_objects
                if obj.type == 'ARMATURE'
            ]

            source_armature = next(
                (
                    obj for obj in source_armatures
                    if obj.animation_data and obj.animation_data.action
                ),
                None
            )

            if not source_armature:
                print("  SKIPPED: No animated armature found.")
                failed += 1
                continue

            source_anim = source_armature.animation_data
            action = source_anim.action
            source_slot = getattr(source_anim, "action_slot", None)
            renamed = normalize_action_bone_names(action, source_slot)
            print("  Normalized bone names:", renamed)
            
            if not action:
                print("  SKIPPED: No action found.")
                failed += 1
                remove_imported_objects(new_objects)
                continue

            # Rename using the FBX filename.
            action.name = name
            name = action.name

            # Remove root motion.
            if IN_PLACE:
                count = make_in_place(action, source_slot)
                print("  In-place curves modified:", count)

            # Attach the action to the existing character.
            add_nla_track(
                target,
                action,
                name,
                mute=MUTE_IMPORTED_TRACKS,
                slot=source_slot
            )

            # Remove the temporary imported rig and any meshes.
            remove_imported_objects(new_objects)

            # Remove any unused auxiliary imported actions.
            for extra in new_actions:
                if extra != action and extra.users == 0:
                    bpy.data.actions.remove(extra)

            print("  Added NLA track:", name)
            imported += 1

        except Exception as error:
            print("  ERROR:", filename, error)
            failed += 1

            new_objects = set(bpy.data.objects) - previous_objects
            remove_imported_objects(new_objects)

            for action in set(bpy.data.actions) - previous_actions:
                if action.users == 0:
                    bpy.data.actions.remove(action)

    bpy.context.scene.frame_set(1)

    print("\n================================")
    print("Animation import completed")
    print("Imported:", imported)
    print("Failed:", failed)
    print("================================")


import_animations()