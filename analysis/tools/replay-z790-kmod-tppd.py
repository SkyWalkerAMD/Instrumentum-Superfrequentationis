#!/usr/bin/env python3
"""Replay the original Intel Mem Timings tPPD display from supplied return observations."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct

from unicorn import Uc, UC_ARCH_X86, UC_MODE_64
from unicorn import x86_const as x86


legacy = runpy.run_path(str(Path(__file__).with_name('replay-board-z790.py')))
Image = legacy['Image']
ELF_SHA = legacy['ELF_SHA']
# Only userspace display, completion-predicate and pure integer code is copied.
# Inputs are numbers from an offline fixture. The view contains no device operations.
SLICES = {
    'return_low_dword': (0x230eb8, 0x230ebb),
    'clear_completion': (0x36e136, 0x36e13d),
    'completion_predicate': (0x36e150, 0x36e159),
    'non_kmod_word_or_null': (0x36f039, 0x36f045),
    'field_mask': (0x4b32c0, 0x4b32d3),
    'extract_field': (0x4b9dc0, 0x4b9de5),
    'tppd_label': (0x8ac884, 0x8ac88b),
    'tppd_bits': (0x8ac9f9, 0x8aca03),
    'keep_field_value': (0x8acbb7, 0x8acbba),
    'stream_field': (0x8acbf4, 0x8acbfc),
}
PAGES = sorted({start & ~0xfff for start, _ in SLICES.values()})
RAM = 0x50000000
HALT = RAM + 0x100
SLOT = RAM + 0x200
STACK = RAM + 0x800


def uint64(value):
    if type(value) is not int or not 0 <= value < 1 << 64:
        raise ValueError('expected an unsigned 64-bit observation')
    return value


def page_bytes(image, page):
    buf = bytearray([0xcc]) * 0x1000
    for start, end in SLICES.values():
        if start & ~0xfff == page:
            buf[start - page:end - page] = image.read(start, end - start)
    return bytes(buf)


def analysis_view(image):
    """PE header for Windows REA. Original virtual addresses are preserved."""
    align, base, opt = 0x1000, 0x200000, 0x98
    header = bytearray(align)
    header[:2] = b'MZ'
    struct.pack_into('<I', header, 0x3c, 0x80)
    header[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<HHIIIHH', header, 0x84, 0x8664, len(PAGES), 0, 0, 0, 0xf0, 0x22)
    struct.pack_into('<H', header, opt, 0x20b)
    struct.pack_into('<I', header, opt + 4, len(PAGES) * align)
    struct.pack_into('<IIQII', header, opt + 16, 0x230eb8 - base, PAGES[0] - base, base, align, align)
    struct.pack_into('<H', header, opt + 40, 6)
    struct.pack_into('<H', header, opt + 48, 6)
    struct.pack_into('<II', header, opt + 56, PAGES[-1] + align - base, align)
    struct.pack_into('<H', header, opt + 68, 3)
    struct.pack_into('<QQQQII', header, opt + 72, 0x100000, align, 0x100000, align, 0, 16)
    pages = []
    for index, page in enumerate(PAGES):
        struct.pack_into('<8sIIIIIIHHI', header, opt + 0xf0 + index * 40, f'.part{index}'.encode(),
                         align, page - base, align, align * (index + 1), 0, 0, 0, 0, 0x60000020)
        pages.append(page_bytes(image, page))
    return bytes(header) + b''.join(pages)


class Display:
    def __init__(self, image):
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.uc.mem_map(RAM, 0x1000)
        for page in PAGES:
            self.uc.mem_map(page, 0x1000)
            self.uc.mem_write(page, page_bytes(image, page))
        self.set('rsp', STACK)

    def set(self, name, value):
        self.uc.reg_write(getattr(x86, 'UC_X86_REG_' + name.upper()), value)

    def reg(self, name):
        return self.uc.reg_read(getattr(x86, 'UC_X86_REG_' + name.upper()))

    def slice(self, start, end):
        self.uc.emu_start(start, end, count=100)
        if self.reg('rip') != end:
            raise RuntimeError(f'unexpected endpoint {self.reg("rip"):#x} for {start:#x}')

    def ready(self, observation, prior_scalar=0):
        # SLOT holds only one supplied number. Execute the original scalar load so
        # we can independently vary the preceding accumulator value and the comparison input.
        self.uc.mem_write(SLOT, struct.pack('<Q', uint64(observation)))
        self.set('rdx', SLOT)
        self.set('rax', uint64(prior_scalar))
        self.uc.emu_start(0x36e150, HALT, count=3)
        target = self.reg('rip')
        if target not in (0x36e150, 0x36e159):
            raise RuntimeError(f'unexpected completion branch {target:#x}')
        return target == 0x36e159

    def show(self, word):
        self.set('rax', uint64(word))
        self.slice(0x230eb8, 0x230eba)
        low_dword = self.reg('rax')
        self.uc.mem_write(SLOT, struct.pack('<I', low_dword))
        self.slice(0x8ac9f9, 0x8aca03)
        high_bit, low_bit = struct.unpack('<II', struct.pack('<Q', self.reg('rax')))
        self.set('rdi', SLOT)
        self.set('esi', low_bit)
        self.set('edx', high_bit)
        self.set('rsp', STACK)
        self.uc.mem_write(STACK, struct.pack('<Q', HALT))
        self.slice(0x4b9dc0, HALT)
        self.slice(0x8acbb7, 0x8acbba)
        self.slice(0x8acbf4, 0x8acbf7)
        return low_dword, self.reg('esi')


def replay_kmod(image, completion_values, returned_word=None):
    """Only explicitly supplied completion observations and a known returned word are consumed."""
    if returned_word is not None:
        uint64(returned_word)
    processor = Display(image)
    observed = 0
    ready = False
    for status in completion_values:
        observed += 1
        ready = processor.ready(status)
        if ready:
            break
    dword, value = (processor.show(returned_word) if ready and returned_word is not None else (None, None))
    return {'completion_reached': ready, 'samples_consumed': observed,
            'observed_low_dword': dword, 'display': value}


def replay_non_kmod(image, mapped, word=None):
    """Compare the fixed post-mapping branch with known mapped data or an explicit null result."""
    if type(mapped) is not bool or (mapped is False and word is not None):
        raise ValueError('use either a mapped sample or an explicit null mapping')
    if mapped and word is None:
        return {'mapping_observed': True, 'observed_low_dword': None, 'display': None}
    processor = Display(image)
    if mapped:
        if not 0 <= uint64(word) <= 0xffffffff:
            raise ValueError('the non-kmod mapping supplies one DWORD')
        processor.uc.mem_write(SLOT, struct.pack('<I', word))
    processor.set('rax', SLOT if mapped else 0)
    processor.slice(0x36f039, 0x36f045 if mapped else 0x36efd4)
    dword, value = processor.show(processor.reg('eax'))
    return {'mapping_observed': mapped, 'observed_low_dword': dword, 'display': value}


def verify(image):
    word = 0xdeadbeef00b00000
    cases = [
        ('failure reported, no completion available', [], None, False, 0, None, None),
        ('zero completion', [0], word, False, 1, None, None),
        ('nonzero completion other than one', [2, 0xffffffffffffffff], word, False, 2, None, None),
        ('only low 32 bits equal one', [0, 2, 0x100000001], word, False, 3, None, None),
        ('complete but word absent', [1], None, True, 1, None, None),
        ('complete with observed zero', [1], 0, True, 1, 0, 0),
        ('known upper bits and zero low dword', [1], 0xfeedface00000000, True, 1, 0, 0),
        ('not ready then ready with known word', [2, 1], word, True, 2, 0xb00000, 11),
        ('first ready exits before next status', [1, 2], 0x12345678fff0ffff, True, 1, 0xfff0ffff, 15),
        ('field unaffected by high and neighbouring bits', [1], 0x12345678ff0fffff, True, 1, 0xff0fffff, 0),
        ('unready after 101 observations', [0] * 101, word, False, 101, None, None),
        ('ready on observation 103', [0] * 102 + [1], word, True, 103, 0xb00000, 11),
    ]
    kmod = []
    for label, observations, result_word, ready, count, expected_dword, expected_display in cases:
        result = replay_kmod(image, observations, result_word)
        assert (result['completion_reached'], result['samples_consumed'], result['observed_low_dword'],
                result['display']) == (ready, count, expected_dword, expected_display)
        kmod.append({'case': label,
                     'completion_runs': [[hex(status), len(list(run))] for status, run in itertools.groupby(observations)],
                     'given_return_word': None if result_word is None else hex(result_word), **result})
    non_kmod = []
    for label, mapped, data, expected in [
        ('known null mapping', False, None, 0), ('known mapped zero', True, 0, 0),
        ('known mapped value', True, 0x00b00000, 11), ('mapped with no captured word', True, None, None),
    ]:
        result = replay_non_kmod(image, mapped, data)
        assert result['display'] == expected
        non_kmod.append({'case': label, **result})
    processor = Display(image)
    processor.uc.mem_write(SLOT, struct.pack('<Q', 1))
    processor.set('rax', SLOT)
    processor.slice(*SLICES['clear_completion'])
    assert processor.uc.mem_read(SLOT, 8) == bytes(8)
    label_ref = 0x8ac88b + struct.unpack('<i', image.read(0x8ac887, 4))[0]
    assert image.read(label_ref, 5) == b'tPPD\0'
    # The diagnostic and accumulator values are synthetic. No real error encoding
    # is inferred: the original overwrites the accumulator before its comparison.
    diagnostic_cases = []
    for note, prior in [('ok', 0), ('error', 0xffffffffffffffff)]:
        assert processor.ready(1, prior)
        low, display = processor.show(word)
        assert display == 11
        diagnostic_cases.append({'fixture_request_status': note, 'synthetic_prior_accumulator': hex(prior),
                                 'completion': '0x1', 'given_return_word': hex(word),
                                 'observed_low_dword': low, 'display': display})
    return {
        'module': 'OCPak_1506/octool-linux/octool', 'source_sha256': ELF_SHA,
        'hardware_accessed': False, 'original_process_executed': False,
        'scope': 'Original userspace Intel Mem Timings tPPD display for the Z790/Raptor Lake-S reference. Corpus inputs provide only known numeric completion observations and optional known return values.',
        'original_path': {
            'intel_memtime_timings_adl': '0x8aa9e0', 'RW_MMIO_Rd_MMIO': '0x230ea0', 'Read_MMIO': '0x36ef70',
            'label': {'instruction': '0x8ac884', 'literal': hex(label_ref), 'text': 'tPPD'},
            'kmod_completion': {'comparison': '0x36e153', 'loop': '0x36e157',
                                'test': 'Unsigned 64-bit completion observation equals exactly one.'},
            'completed_word': {'low_dword': '0x230eb8', 'bits': [23,20], 'bounds': '0x8ac9f9',
                               'print_integer': '0x8acbf7'},
            'previous_paths': 'docs/validation/six-z790-tppd.json',
        },
        'initial_completion': {'source': '0x36e136', 'before': 1, 'after': 0,
                               'scope': 'This store initializes the completion indicator alone. The display requires an independently supplied return word.'},
        'kmod_cases': kmod, 'external_diagnostic_controls': diagnostic_cases, 'non_kmod_cases': non_kmod,
        'limits': 'No timeout or error substitution occurs in the observed completion predicate. Exhausting a fixture means no later completion was observed. A lower-level error report alone establishes neither a display value nor a confirmed read. Even after completion, an uncaptured word remains unknown. The original zeros a null non-kmod mapping. Actual driver responses, physical effects and sample provenance are outside this replay.',
    }


def collect_rea(image, directory):
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)

    def response(label):
        reply = json.loads((directory / (label + '.json')).read_text(encoding='utf-8'))
        if reply.get('isError'):
            raise ValueError('REA error for ' + label)
        return reply['structuredContent']

    view = (directory / 'tppd-return-view.exe').read_bytes()
    if view != analysis_view(image):
        raise ValueError('REA input differs from the verified ELF slices')
    digest = hashlib.sha256(view).hexdigest()
    session = response('active')['result']
    assert session['open'] and session['sha256'] == response('open')['result']['sha256'] == digest
    selected = {'return_low_dword': [0x230eb8], 'clear_completion': [0x36e136],
                'completion_predicate': [0x36e150, 0x36e153, 0x36e157],
                'non_kmod_word_or_null': [0x36f03c, 0x36f03e, 0x36f041, 0x36f043],
                'field_mask': [0x4b32cb, 0x4b32cd], 'extract_field': [0x4b9dd6, 0x4b9ddc, 0x4b9de1],
                'tppd_label': [0x8ac884], 'tppd_bits': [0x8ac9f9], 'keep_field_value': [0x8acbb7],
                'stream_field': [0x8acbf4, 0x8acbf7]}
    entries = []
    for name, addresses in selected.items():
        start, end = SLICES[name]
        raw = image.read(start, end - start)
        evidence = response(name)
        assert evidence['subject']['digest']['sha256'] == digest
        listing = {int(line.split(':', 1)[0], 16): line.split(': ',1)[1]
                   for line in evidence['normalized_result']['instructions']}
        native = {ins.address: bytes(ins.bytes).hex() for ins in decoder.disasm(raw, start)}
        entries.append({'fragment': name, 'original_va': hex(start), 'end_va_exclusive': hex(end),
                        'elf_slice_sha256': hashlib.sha256(raw).hexdigest(),
                        'rea_evidence_id': evidence['evidence_id'],
                        'instructions': [{'va': hex(pc), 'elf_bytes': native[pc], 'ghidra': listing[pc]}
                                         for pc in addresses]})
    analysis = response('gate-analysis')
    assert int(analysis['normalized_result']['procedure']['address'], 16) == 0x36e150
    response('close')
    return {'source_sha256': ELF_SHA, 'view_sha256': digest,
            'server': session['server_identity']['package']['version'],
            'provider': session['analysis_provider_binding']['provider'],
            'methods': ['open_binary','binary_session','read_function_instructions','analyze_function','close_binary'],
            'fragment_analysis': entries, 'predicate_dossier': analysis['evidence_id'],
            'limits': 'The PE is an analysis view of ten original-VA fragments only. Trap padding outside their extents is synthetic. Only instructions inside original ELF extents are reported. The full target and the analysis view were never executed by the operating system.'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('original', type=Path)
    parser.add_argument('--analysis-view', type=Path)
    parser.add_argument('--rea-results', type=Path)
    parser.add_argument('--check', type=Path)
    parser.add_argument('--output', type=Path)
    opts = parser.parse_args()
    image = Image(opts.original)
    if opts.analysis_view:
        opts.analysis_view.write_bytes(analysis_view(image))
    report = {'replay': verify(image)}
    if opts.rea_results:
        report['rea'] = collect_rea(image, opts.rea_results)
    if opts.check:
        expected = json.loads(opts.check.read_text(encoding='utf-8'))
        for key,value in report.items():
            if expected.get(key) != value:
                raise ValueError('unexpected result in ' + key)
    if opts.output:
        opts.output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8', newline='\n')
    replay = report['replay']
    print(f'{len(replay["kmod_cases"])} kmod display cases, {len(replay["non_kmod_cases"])} non-kmod controls, '
          f'{len(replay["external_diagnostic_controls"])} external diagnostic controls, one completion reset')


if __name__ == '__main__':
    main()
