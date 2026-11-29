"""Read-only RenderDoc replay diagnostic, not a runtime depth selector.

In qrenderdoc's Python shell with a D3D12 frame capture open:
    exec(open(r'<checkout>/scripts/analysis/fg_depth_event.py', encoding='utf8').read())
    inspect_fg_depth(pyrenderdoc, EVENT, [SELECTED_ID, OTHER_ID], WIDTH, HEIGHT)

Use the SR prep compute dispatch as EVENT. Read the selected resource ID from
its depth SRV and the other render-sized DSV resource IDs from the same capture
(Resource Inspector); pass ResourceId numbers, not live pointers or view IDs.
One bounded 8x8 center grid per texture, mip 0/slice 0, after that dispatch.
No barrier, injection, or game resource edits. Print the report to the shell.
"""
import json
import math


def compare_grid(ids, width, height, sample):
    if len(ids) < 2 or len(ids) > 16 or len(set(ids)) != len(ids):
        raise ValueError('need 2..16 distinct same-capture resource IDs, selected first')
    if min(width, height) < 8:
        raise ValueError('grid needs width and height >= 8')
    points = [((2*x+1)*width//16, (2*y+1)*height//16) for y in range(8) for x in range(8)]
    rows = []
    for rid in ids:
        values = [sample(rid, x, y) for x, y in points]
        valid = [z for z in values if math.isfinite(z) and 0 <= z <= 1]
        rows.append(dict(resource=rid, far=valid.count(1), nonFar=sum(z < 1 for z in valid),
                         invalid=64-len(valid), min=min(valid, default=None), max=max(valid, default=None)))
    contrast = (all(not r['invalid'] for r in rows) and rows[0]['far'] == 64
                and any(r['nonFar'] for r in rows[1:]))
    return dict(grid='8x8 centers; far=1; not a full texture or a scene-identity test',
                selectedGridFarOtherNonFar=contrast, candidates=rows)


def inspect_fg_depth(ctx, event, ids, width, height):
    import renderdoc as rd
    if not ctx.IsCaptureLoaded():
        raise ValueError('open a graphics capture first')
    original = ctx.CurEvent()
    def replay(controller):
        try:
            controller.SetFrameEvent(event, True)
            pending = list(controller.GetRootActions())
            action = None
            while pending:
                item = pending.pop()
                if item.eventId == event:
                    action = item
                    break
                pending.extend(item.children)
            if not action or not (action.flags & rd.ActionFlags.Dispatch):
                raise ValueError('select the exact SR prep dispatch event')
            textures = {int(str(t.resourceId).split('::')[-1]): t for t in controller.GetTextures()}
            for rid in ids:
                t = textures[rid]
                if ((t.width, t.height, t.arraysize, t.msSamp, t.depth) != (width, height, 1, 1, 1)
                        or not (t.creationFlags & rd.TextureCategory.DepthTarget)):
                    raise ValueError(f'{rid}: expected a matching single-sample 2D depth target')
            def pick(rid, x, y):
                return controller.PickPixel(textures[rid].resourceId, x, y, rd.Subresource(), rd.CompType.Depth).floatValue[0]
            result = compare_grid(ids, width, height, pick)
            print(json.dumps(dict(event=event, capture=ctx.GetCaptureFilename(), width=width, height=height, **result)))
        finally:
            controller.SetFrameEvent(original, True)
    ctx.Replay().BlockInvoke(replay)
