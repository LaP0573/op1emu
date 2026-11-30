"""Stand-ins for the unit's factory content that the emulator's disk does not have (written by make_disk.py).

INVENTED, NOT THE UNIT'S: the files are the shapes the firmware asks for (logged with op1emu --json-keys: a patch's
type, knobs, adsr, fx_type/fx_params/fx_active, lfo_type/lfo_params/lfo_active, name, synth_version/drum_version;
op1_factory.json's groups synth_types, fx_types, lfo_types, drum_types with type, name, default_params), with
names from the unit's own folders (content/synth_presets/*, content/drum_presets/*) and its log (the effects in
its chains) and made-up numbers. Replace them with a copy of the unit's disk to boot as the unit does.
"""
import json, os

SYNTHS = ['cluster', 'fm', 'sampler', 'dna', 'dr.wave', 'pulse', 'phase', 'dsynth', 'vocoder', 'digital', 'string',
          'voltage', 'amp', 'dimension']
FX = ['delay', 'mother', 'nitro', 'grid', 'spring', 'punch', 'fazer', 'cwo', 'terminal', 'phone']
LFO = ['bend', 'crank', 'element', 'midi', 'random', 'tremolo', 'value']
DRUMS = ['drum', 'dbox']
MID = [16384] * 8
ADSR = [64, 10746, 32767, 14096, 4000, 64, 4000, 4000]


def factory():
    return {
        'synth_types': [{'id': i, 'type': t, 'name': t, 'default_params': MID, 'knobs': MID, 'adsr': ADSR}
                        for i, t in enumerate(SYNTHS)],
        'fx_types': [{'id': i, 'type': t, 'name': t, 'default_params': MID} for i, t in enumerate(FX)],
        'lfo_types': [{'id': i, 'type': t, 'name': t, 'default_params': [16000, 16000, 16000, 16000, 0, 0, 0, 0]}
                      for i, t in enumerate(LFO)],
        'drum_types': [{'id': i, 'type': t, 'name': t, 'default_params': MID, 'knobs': MID,
                        'dyna_env': [0, 8192, 0, 0, 0, 0, 0, 0]} for i, t in enumerate(DRUMS)],
    }


def synth_patch(t, name):
    return {'type': t, 'name': name, 'synth_version': 2, 'octave': 0, 'knobs': MID, 'adsr': ADSR,
            'fx_type': 'delay', 'fx_params': MID, 'fx_active': False,
            'lfo_type': 'tremolo', 'lfo_params': [16000, 16000, 16000, 16000, 0, 0, 0, 0], 'lfo_active': False}


def drum_patch(t, name):
    return {'type': t, 'name': name, 'drum_version': 2, 'octave': 0, 'knobs': MID,
            'dyna_env': [0, 8192, 0, 0, 0, 0, 0, 0], 'pitch': [0] * 24,
            'fx_type': 'delay', 'fx_params': MID, 'fx_active': False,
            'lfo_type': 'tremolo', 'lfo_params': [16000, 16000, 16000, 16000, 0, 0, 0, 0], 'lfo_active': False}


def seq(kind):
    return {'swing': 50, 'timing': 24, 'playmode': 0, 'euclidean': 0, 'steps': 16, 'velocity': 100,
            'length': 16, 'speed': 0, 'gridtype': 0, 'points': []}


SEQUENCERS = {k: seq(k) for k in ['endless_synth', 'endless_drum', 'sketch_synth', 'sketch_drum'] +
              ['endless_%s%d' % (t, i) for t in ('synth', 'drum') for i in (2, 3, 4)]}
SEQUENCERS.update({'endless_active_synth_slot': 0, 'endless_active_drum_slot': 0})
for t in ('synth', 'drum'):   # key names from the firmware's strings next to each sequencer's messages
    SEQUENCERS['arpeggio_' + t] = {'timing': 24, 'swing': 50, 'octave': 0, 'length': 16}
    SEQUENCERS['ok_' + t] = {'swing': 50, 'length': 16, 'notes': [], 'velocities': []}
    SEQUENCERS['drumseq_' + t] = {'swing': 50, 'length': 16, 'start': 0, 'version': 1, 'notes': []}


def write(root, manifest):
    files = {
        'content/op1_factory.json': factory(),
        'content/synth_slots.json': [synth_patch(SYNTHS[i % len(SYNTHS)], 'slot %d' % (i + 1)) for i in range(8)],
        'content/drum_slots.json': [drum_patch('drum', 'kit %d' % (i + 1)) for i in range(8)],
        'content/op1.json': {'global': {}, 'master': {}},
        'user/op1.json': {'global': {}, 'sequencers': SEQUENCERS, 'master': {'volumes': [24000] * 4, 'pans': [16384] * 4, 'eq_params': [16384] * 3,
                                                    'eq': MID, 'params': MID, 'master_params': MID, 'fx_type': 'spring', 'fx_params': MID,
                                                    'master_fx_type': 'spring', 'master_fx_params': MID, 'fx_active': False,
                                                    'subscreen': 0,
                                                    'trick_1': {'type': 'spring', 'fx_type': 'spring', 'params': MID,
                                                                'fx_params': MID, 'has_data': True},
                                                    'trick_2': {'type': 'delay', 'fx_type': 'delay', 'params': MID,
                                                                'fx_params': MID, 'has_data': True}}},
    }
    for t in SYNTHS:
        files['content/synth_presets/%s/standin.json' % t] = synth_patch(t, 'standin')
    for t in DRUMS:
        files['content/drum_presets/%s/standin.json' % t] = drum_patch(t, 'standin')
    for path, doc in files.items():
        full = os.path.join(root, path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        if os.path.exists(full):
            continue
        json.dump(doc, open(full, 'w'), separators=(',', ':'))
        manifest['files'][path] = 'invented stand-in (tools/standin_content.py)'
