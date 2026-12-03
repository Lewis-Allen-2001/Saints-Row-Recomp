# renderdoc_dump2.py - run inside RenderDoc (Window > Python Shell > Scripting > Run) with the F9 capture open.
# Finds the full-screen images that draws read back and saves them, as PNG WITH alpha (and per-channel min / max) into
# D:\SaintsRowRecomp\captures\renderdoc_dump2. Picked from renderdoc_dump.txt (PLAN.md R44): the full-screen images
# read by the late passes, where the cutscene depth of field probably finds its depth.

import os

import renderdoc as rd

OUT_DIR = r"D:\SaintsRowRecomp\captures\renderdoc_dump2"
MAX_SAVES = 16


def flatten(actions, out):
    for a in actions:
        out.append(a)
        flatten(a.children, out)


def read_ids(st):
    ids = []
    try:
        lst = st.GetReadOnlyResources(rd.ShaderStage.Pixel)
    except Exception:
        return ids
    for x in lst:
        for attr in ("resource", "resourceId"):
            r = getattr(x, attr, None)
            if r is not None and r != rd.ResourceId.Null():
                ids.append(r)
                break
        else:
            for d in getattr(x, "resources", None) or []:
                if d.resourceId != rd.ResourceId.Null():
                    ids.append(d.resourceId)
            desc = getattr(x, "descriptor", None)
            if desc is not None and desc.resource != rd.ResourceId.Null():
                ids.append(desc.resource)
    return ids


def run(controller):
    os.makedirs(OUT_DIR, exist_ok=True)
    texs = {t.resourceId: t for t in controller.GetTextures()}
    actions = []
    flatten(controller.GetRootActions(), actions)
    draws = [a for a in actions if a.flags & rd.ActionFlags.Drawcall]
    lines = ["capture %s, draws %d" % (pyrenderdoc.GetCaptureFilename(), len(draws))]
    saved = 0
    done = set()
    # Full-screen (>= 1280 wide), uncompressed images that draws read = render results fed back into later passes
    # (where depth of field gets its picture and its depth).
    for a in draws:
        if saved >= MAX_SAVES:
            break
        controller.SetFrameEvent(a.eventId, True)
        st = controller.GetPipelineState()
        for r in read_ids(st):
            t = texs.get(r)
            if t is None or t.width < 1280 or t.height < 700 or t.format.Name().startswith("BC") \
                    or "D32" in t.format.Name() or t.height > 2000 or r in done:
                continue
            done.add(r)
            try:
                mn, mx = controller.GetMinMax(r, rd.Subresource(0, 0, 0), rd.CompType.UNorm)
                mm = "min %s max %s" % ([round(v, 4) for v in mn.floatValue], [round(v, 4) for v in mx.floatValue])
            except Exception as e:
                mm = "minmax error %s" % e
            try:
                ps = st.GetShader(rd.ShaderStage.Pixel)
            except Exception:
                ps = "?"
            name = "eid%06d_%s.png" % (a.eventId, str(r).split("::")[-1])
            lines.append("%s | eid %d ps %s | %s %dx%d %s | %s" % (name, a.eventId, ps, r, t.width, t.height,
                                                                 t.format.Name(), mm))
            s = rd.TextureSave()
            s.resourceId = r
            s.destType = rd.FileType.PNG
            s.alpha = rd.AlphaMapping.Preserve
            s.typeCast = rd.CompType.UNorm
            try:
                controller.SaveTexture(s, os.path.join(OUT_DIR, name))
                saved += 1
            except Exception as e:
                lines.append("save error %s %s" % (name, e))
    with open(os.path.join(OUT_DIR, "dump2.txt"), "w") as f:
        f.write("\n".join(lines))
    print("renderdoc_dump2: done, %d pictures -> %s" % (saved, OUT_DIR))


pyrenderdoc.Replay().BlockInvoke(run)
