# renderdoc_dump.py - run inside RenderDoc (Window > Python Shell > Run Script) with a Saints Row capture open.
# Writes renderdoc_dump\dump.txt next to the capture: every draw / dispatch / copy / resolve of the frame with its
# render targets, depth target and the textures its pixel shader reads, plus the min / max of each depth-like
# (single-channel float) texture read, and PNG pictures of the textures read by the last post-processing passes.
# Read by Claude to find why the cutscene depth of field blurs the whole frame (PLAN.md R43).

import os

import renderdoc as rd

ctx = pyrenderdoc
OUT_DIR = os.path.join(os.path.dirname(ctx.GetCaptureFilename()), "renderdoc_dump")
LAST_PASSES_TO_SAVE = 40  # pictures of the inputs of the last N draws
MAX_PICTURES = 40


def act_name(controller, a):
    try:
        return a.GetName(controller.GetStructuredFile())
    except Exception:
        return getattr(a, "customName", "") or getattr(a, "name", "")


def flatten(actions, out):
    for a in actions:
        out.append(a)
        flatten(a.children, out)


def ids_of(lst):
    ids = []
    for x in lst:
        for attr in ("resource", "resourceId"):
            r = getattr(x, attr, None)
            if r is not None and r != rd.ResourceId.Null():
                ids.append(r)
                break
        else:
            descs = getattr(x, "resources", None)  # older BoundResourceArray
            if descs:
                for d in descs:
                    if d.resourceId != rd.ResourceId.Null():
                        ids.append(d.resourceId)
            desc = getattr(x, "descriptor", None)  # newer UsedDescriptor
            if desc is not None and desc.resource != rd.ResourceId.Null():
                ids.append(desc.resource)
    return ids


def run(controller):
    os.makedirs(OUT_DIR, exist_ok=True)
    texs = {t.resourceId: t for t in controller.GetTextures()}
    lines = []

    def tdesc(rid):
        t = texs.get(rid)
        if t is None:
            return "%s(buffer?)" % rid
        return "%s %dx%d %s mips%d ms%d" % (rid, t.width, t.height, t.format.Name(), t.mips, t.msSamp)

    def minmax(rid):
        try:
            mn, mx = controller.GetMinMax(rid, rd.Subresource(0, 0, 0), rd.CompType.Typeless)
            return "min %.6f max %.6f" % (mn.floatValue[0], mx.floatValue[0])
        except Exception as e:
            return "minmax error %s" % e

    actions = []
    flatten(controller.GetRootActions(), actions)
    work = [a for a in actions if a.flags & (rd.ActionFlags.Drawcall | rd.ActionFlags.Dispatch |
                                            rd.ActionFlags.Copy | rd.ActionFlags.Resolve | rd.ActionFlags.Clear)]
    lines.append("actions %d, draws/dispatches/copies %d, textures %d" % (len(actions), len(work), len(texs)))
    lines.append("== all textures")
    for rid in texs:
        lines.append("  " + tdesc(rid))

    reads_by_event = []
    for i, a in enumerate(work):
        controller.SetFrameEvent(a.eventId, True)
        st = controller.GetPipelineState()
        try:
            outs = ids_of(st.GetOutputTargets())
        except Exception:
            outs = []
        try:
            d = st.GetDepthTarget()
            depth = getattr(d, "resource", getattr(d, "resourceId", rd.ResourceId.Null()))
        except Exception:
            depth = rd.ResourceId.Null()
        try:
            reads = ids_of(st.GetReadOnlyResources(rd.ShaderStage.Pixel))
        except Exception as e:
            reads = []
            lines.append("  (read-only resources error %s)" % e)
        try:
            ps = st.GetShader(rd.ShaderStage.Pixel)
        except Exception:
            ps = rd.ResourceId.Null()
        lines.append("EID %d %s | flags %s | ps %s" % (a.eventId, act_name(controller, a), str(a.flags), ps))
        for r in outs:
            lines.append("   RT   " + tdesc(r))
        if depth != rd.ResourceId.Null():
            lines.append("   DEPTH " + tdesc(depth))
        for r in reads:
            t = texs.get(r)
            extra = ""
            if t is not None and t.format.compCount == 1:
                extra = " | " + minmax(r)
            lines.append("   READ " + tdesc(r) + extra)
        reads_by_event.append((a.eventId, reads, outs))
        if i % 200 == 0:
            print("renderdoc_dump: %d / %d" % (i, len(work)))

    # Pictures of what the last passes read and write (post-processing: depth of field, bloom, ...).
    saved = 0
    seen = set()
    for eid, reads, outs in reads_by_event[-LAST_PASSES_TO_SAVE:]:
        controller.SetFrameEvent(eid, True)
        for kind, lst in (("read", reads), ("rt", outs)):
            for r in lst:
                if saved >= MAX_PICTURES or (r, eid) in seen or r not in texs:
                    continue
                seen.add((r, eid))
                s = rd.TextureSave()
                s.resourceId = r
                s.destType = rd.FileType.PNG
                s.alpha = rd.AlphaMapping.Discard
                path = os.path.join(OUT_DIR, "eid%06d_%s_%s.png" % (eid, kind, str(r).replace("::", "_")
                                                                       .replace("ResourceId", "res")))
                try:
                    controller.SaveTexture(s, path)
                    saved += 1
                except Exception as e:
                    lines.append("save error %s %s" % (path, e))

    with open(os.path.join(OUT_DIR, "dump.txt"), "w") as f:
        f.write("\n".join(lines))
    print("renderdoc_dump: done, %d lines, %d pictures -> %s" % (len(lines), saved, OUT_DIR))


ctx.Replay().BlockInvoke(run)
