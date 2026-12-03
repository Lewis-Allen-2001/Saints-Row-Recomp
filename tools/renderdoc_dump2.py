# renderdoc_dump2.py - run inside RenderDoc (Window > Python Shell > Scripting > Run) with the F9 capture open.
# Saves chosen textures, at chosen events, as PNG WITH alpha (and per-channel min / max) into
# D:\SaintsRowRecomp\captures\renderdoc_dump2. Picked from renderdoc_dump.txt (PLAN.md R44): the full-screen images
# read by the late passes, where the cutscene depth of field probably finds its depth.

import os

import renderdoc as rd

OUT_DIR = r"D:\SaintsRowRecomp\captures\renderdoc_dump2"
# (event id, resource id number)
WANTED = [(4101, 54025), (6962, 54040), (6962, 54041), (7062, 54040), (7205, 54041), (7205, 54025),
          (7463, 54025), (7463, 70741), (7222, 54049), (1792, 53317)]


def run(controller):
    os.makedirs(OUT_DIR, exist_ok=True)
    texs = {int(str(t.resourceId).split("::")[-1]): t for t in controller.GetTextures()}
    lines = []
    for eid, num in WANTED:
        t = texs.get(num)
        if t is None:
            lines.append("%d %d: no such texture" % (eid, num))
            continue
        controller.SetFrameEvent(eid, True)
        try:
            mn, mx = controller.GetMinMax(t.resourceId, rd.Subresource(0, 0, 0), rd.CompType.UNorm)
            lines.append("eid %d res %d %dx%d %s min %s max %s" % (eid, num, t.width, t.height, t.format.Name(),
                                                                   list(mn.floatValue), list(mx.floatValue)))
        except Exception as e:
            lines.append("eid %d res %d minmax error %s" % (eid, num, e))
        s = rd.TextureSave()
        s.resourceId = t.resourceId
        s.destType = rd.FileType.PNG
        s.alpha = rd.AlphaMapping.Preserve
        s.typeCast = rd.CompType.UNorm
        path = os.path.join(OUT_DIR, "eid%06d_res%d.png" % (eid, num))
        try:
            controller.SaveTexture(s, path)
        except Exception as e:
            lines.append("save error %s %s" % (path, e))
    with open(os.path.join(OUT_DIR, "dump2.txt"), "w") as f:
        f.write("\n".join(lines))
    print("renderdoc_dump2: done -> %s" % OUT_DIR)


pyrenderdoc.Replay().BlockInvoke(run)
