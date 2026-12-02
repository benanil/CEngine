
import bpy

# Preserve current evaluated/deformed mesh geometry.
depsgraph = bpy.context.evaluated_depsgraph_get()

armatures = [
    obj for obj in bpy.context.scene.objects
    if obj.type == 'ARMATURE'
]

# Remove all old bone vertex groups
for obj in bpy.context.scene.objects:
    if obj.type == 'MESH':
        obj.vertex_groups.clear()

for armature in armatures:
    for obj in bpy.context.scene.objects:
        if obj.type != 'MESH':
            continue

        if not any(
            mod.type == 'ARMATURE' and mod.object == armature
            for mod in obj.modifiers
        ):
            continue

        # Bake evaluated geometry in world space.
        evaluated = obj.evaluated_get(depsgraph)
        mesh = bpy.data.meshes.new_from_object(
            evaluated,
            depsgraph=depsgraph,
            preserve_all_data_layers=True
        )

        if mesh is None:
            continue

        mesh.transform(obj.matrix_world)

        old_mesh = obj.data
        obj.data = mesh

        # Reset object transform because it is now baked.
        obj.matrix_world.identity()

        # Remove old armature modifiers.
        for mod in list(obj.modifiers):
            if mod.type == 'ARMATURE' and mod.object == armature:
                obj.modifiers.remove(mod)

        if old_mesh.users == 0:
            bpy.data.meshes.remove(old_mesh)

# Delete all armatures.
for armature in armatures:
    bpy.data.objects.remove(armature, do_unlink=True)

print("Armatures removed. Deformed meshes preserved.")