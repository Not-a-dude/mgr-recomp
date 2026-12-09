"""Run via qrenderdoc --python; input/output from MGR_RDC_INPUT/OUTPUT.
Replay only while the game is stopped. Captures stay local/private.
"""
import hashlib, json, os, traceback
import renderdoc as rd
out = {}
remote = ctrl = None
try:
    result, remote = rd.CreateRemoteServerConnection(os.environ.get('MGR_RDC_SERVER', '127.0.0.1:39920'))
    out['connect'] = str(result)
    if not remote:
        raise RuntimeError('Remote unavailable')
    result, ctrl = remote.OpenCapture(0xffffffff, os.environ['MGR_RDC_INPUT'], rd.ReplayOptions(), None)
    out['replay'] = str(result)
    if not ctrl:
        raise RuntimeError('Replay unavailable')
    out['textures'] = [dict(id=str(t.resourceId), width=t.width, height=t.height,
        samples=t.msSamp, format=t.format.Name(), flags=str(t.creationFlags)) for t in ctrl.GetTextures()]
    actions = []
    def visit(items):
        for a in items:
            actions.append(dict(event=a.eventId, name=a.GetName(ctrl.GetStructuredFile()),
                flags=str(a.flags), count=a.numIndices, instances=a.numInstances,
                outputs=[str(x) for x in a.outputs], depth=str(a.depthOut)))
            visit(a.children)
    visit(ctrl.GetRootActions())
    out['actions'] = actions
    out['counters'] = []
    for c in ctrl.EnumerateCounters():
        d = ctrl.DescribeCounter(c)
        out['counters'].append(dict(id=int(c), name=d.name, description=d.description,
            unit=str(d.unit), type=str(d.resultType)))
    if os.environ.get('MGR_RDC_TIMINGS') == '1':
        values = ctrl.FetchCounters([rd.GPUCounter.EventGPUDuration])
        out['durations_seconds'] = [dict(event=v.eventId, seconds=v.value.d) for v in values]
        # Restrict state inspection to the expensive actual draws; SetFrameEvent
        # replays GPU work and must not run alongside a live game.
        by_event = {a['event']: a for a in actions}
        out['expensive_draw_states'] = []
        draws = [v for v in out['durations_seconds']
                 if 'Draw' in by_event.get(v['event'], {}).get('name', '')]
        for v in sorted(draws, key=lambda v: v['seconds'], reverse=True)[:12]:
            ctrl.SetFrameEvent(v['event'], True)
            s = ctrl.GetVulkanPipelineState()
            p = ctrl.GetPipelineState()
            state = dict(event=v['event'], seconds=v['seconds'],
                pipeline=str(p.GetGraphicsPipelineObject()),
                renderpass=str(s.currentPass.renderpass.resourceId),
                subpass=s.currentPass.renderpass.subpass,
                framebuffer=[s.currentPass.framebuffer.width, s.currentPass.framebuffer.height],
                depth_test=s.depthStencil.depthTestEnable,
                depth_write=s.depthStencil.depthWriteEnable,
                stencil_test=s.depthStencil.stencilTestEnable,
                shaders={}, reads={})
            for name, stage, shader in [('vertex', rd.ShaderStage.Vertex, s.vertexShader),
                                        ('fragment', rd.ShaderStage.Fragment, s.fragmentShader)]:
                reflection = shader.reflection
                state['shaders'][name] = dict(id=str(shader.resourceId), entry=shader.entryPoint,
                    spirv_sha256=hashlib.sha256(bytes(reflection.rawBytes)).hexdigest() if reflection else None)
                state['reads'][name] = [dict(resource=str(d.descriptor.resource),
                    type=str(d.descriptor.type)) for d in p.GetReadOnlyResources(stage, True)]
            out['expensive_draw_states'].append(state)
except Exception:
    out['error'] = traceback.format_exc()
finally:
    if ctrl: remote.CloseCapture(ctrl)
    if remote: remote.ShutdownConnection()
    with open(os.environ['MGR_RDC_OUTPUT'], 'w') as f: json.dump(out, f, indent=2)
    os._exit(0)
