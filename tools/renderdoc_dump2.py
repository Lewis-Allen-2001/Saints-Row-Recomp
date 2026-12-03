# renderdoc_dump2.py - run inside RenderDoc (Window > Python Shell > Scripting > Run) with the F9 capture open.
# Finds the full-screen images that draws read back and saves them, as PNG WITH alpha (and per-channel min / max) into
# D:\SaintsRowRecomp\captures\renderdoc_dump2. Picked from renderdoc_dump.txt (PLAN.md R44): the full-screen images
# read by the late passes, where the cutscene depth of field probably finds its depth.

import os

import renderdoc as rd

OUT_DIR = r"D:\SaintsRowRecomp\captures\renderdoc_dump2"
MAX_SAVES = 30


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


def out_ids(st):
    ids = []
    try:
        for x in st.GetOutputTargets():
            r = getattr(x, "resource", getattr(x, "resourceId", rd.ResourceId.Null()))
            if r != rd.ResourceId.Null():
                ids.append(r)
    except Exception:
        pass
    return ids


def run(controller):
    os.makedirs(OUT_DIR, exist_ok=True)
    log = open(os.path.join(OUT_DIR, "dump2.txt"), "w")

    def say(line):
        log.write(line + "\n")
        log.flush()

    texs = {t.resourceId: t for t in controller.GetTextures()}

    def desc(r):
        t = texs.get(r)
        return "%s %dx%d %s" % (str(r).split("::")[-1], t.width, t.height, t.format.Name()) if t else str(r)

    actions = []
    flatten(controller.GetRootActions(), actions)
    # Full-screen effect passes: non-indexed draws of a few vertices (a quad / triangle covering the screen).
    passes = [a for a in actions if (a.flags & rd.ActionFlags.Drawcall) and not (a.flags & rd.ActionFlags.Indexed)
              and a.numIndices <= 6]
    say("capture %s, actions %d, effect passes %d" % (pyrenderdoc.GetCaptureFilename(), len(actions), len(passes)))
    saved = 0
    done = set()
    for a in passes:
        controller.SetFrameEvent(a.eventId, True)
        st = controller.GetPipelineState()
        try:
            ps = str(st.GetShader(rd.ShaderStage.Pixel)).split("::")[-1]
        except Exception:
            ps = "?"
        reads = [r for r in read_ids(st) if r in texs]
        outs = out_ids(st)
        say("EID %d ps %s verts %d | RT %s | READ %s" % (a.eventId, ps, a.numIndices,
                                                         ", ".join(desc(r) for r in outs),
                                                         ", ".join(desc(r) for r in reads)))
        for r in reads:
            t = texs[r]
            if saved >= MAX_SAVES or r in done or t.width < 320 or t.format.Name().startswith("BC") \
                    or "D32" in t.format.Name():
                continue
            done.add(r)
            try:
                mn, mx = controller.GetMinMax(r, rd.Subresource(0, 0, 0), rd.CompType.UNorm)
                say("   %s min %s max %s" % (desc(r), [round(v, 4) for v in mn.floatValue],
                                            [round(v, 4) for v in mx.floatValue]))
            except Exception as e:
                say("   minmax error %s" % e)
            s = rd.TextureSave()
            s.resourceId = r
            s.destType = rd.FileType.PNG
            s.alpha = rd.AlphaMapping.Preserve
            s.typeCast = rd.CompType.UNorm
            name = "eid%06d_%s.png" % (a.eventId, str(r).split("::")[-1])
            try:
                controller.SaveTexture(s, os.path.join(OUT_DIR, name))
                saved += 1
                say("   saved " + name)
            except Exception as e:
                say("   save error %s %s" % (name, e))
    say("done")
    log.close()
    print("renderdoc_dump2: done, %d pictures -> %s" % (saved, OUT_DIR))


pyrenderdoc.Replay().BlockInvoke(run)
