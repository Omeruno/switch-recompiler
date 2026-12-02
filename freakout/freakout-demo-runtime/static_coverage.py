"""Extend native block coverage along statically justified x86 edges."""

from collections import Counter, deque

from capstone import x86_const

PE_EXECUTE = 0x20000000
PE_READ_INITIALIZED = 0x40000040
PE_WRITE_OR_DISCARD = 0x82000000


def is_transfer(mnemonic):
    return mnemonic.startswith(('j', 'loop')) or mnemonic in ('call', 'ret', 'retn')


def instruction_edges(instruction, table_targets):
    name = instruction.mnemonic.split()[-1]
    if name in ('ret', 'retn'):
        return ()
    end = instruction.address + instruction.size
    if name.startswith(('j', 'loop')) or name == 'call':
        operand = instruction.operands[0]
        if operand.type == x86_const.X86_OP_IMM:
            target = operand.imm & 0xFFFFFFFF
            return (target,) if name == 'jmp' else (target, end)
        if name == 'jmp':
            return table_targets(instruction, operand)
    return (end,)


def extend_static_coverage(module, lifter, read_va, sizes, entry_points=()):
    base = module.OPTIONAL_HEADER.ImageBase
    image = bytearray(module.OPTIONAL_HEADER.SizeOfImage)
    executable = [(base + section.VirtualAddress,
                   base + section.VirtualAddress + min(section.SizeOfRawData,
                                                       section.Misc_VirtualSize or section.SizeOfRawData))
                  for section in module.sections if section.Characteristics & PE_EXECUTE]
    readonly_data = [(base + section.VirtualAddress,
                      base + section.VirtualAddress + min(section.SizeOfRawData,
                                                          section.Misc_VirtualSize or section.SizeOfRawData))
                     for section in module.sections
                     if (section.Characteristics & PE_READ_INITIALIZED) == PE_READ_INITIALIZED
                     and not section.Characteristics & (PE_EXECUTE | PE_WRITE_OR_DISCARD)]

    def code_end(address):
        return next((end for start, end in executable if start <= address < end), 0)

    tables = set()
    indirect = set()
    referenced_tables = {}
    callbacks = set()

    def relocated_code_slots(slot):
        targets = []
        while slot in lifter.reloc_vas:
            data = read_va(slot, 4)
            if len(data) != 4:
                break
            target = int.from_bytes(data, 'little')
            if not code_end(target):
                break
            targets.append(target)
            slot += 4
        return targets

    def table_targets(instruction, operand):
        if operand.type == x86_const.X86_OP_MEM:
            mem = operand.mem
            slot = mem.disp & 0xFFFFFFFF
            displacement = instruction.address + instruction.disp_offset
            if (not mem.base and not mem.segment and mem.index and mem.scale == 4
                    and displacement in lifter.reloc_vas and slot in lifter.reloc_vas):
                targets = relocated_code_slots(slot)
                if targets:
                    tables.add(instruction.address)
                    return targets
        indirect.add(instruction.address)
        return ()

    def enqueue_pointers(instruction):
        # A relocated immediate can install a callback or the base of a vtable.
        for offset, width in ((instruction.imm_offset, instruction.imm_size),
                              (instruction.disp_offset, instruction.disp_size)):
            address = instruction.address + offset
            if width != 4 or address not in lifter.reloc_vas:
                continue
            pointer = int.from_bytes(read_va(address, 4), 'little')
            if offset == instruction.imm_offset and code_end(pointer):
                callbacks.add(pointer)
                targets.append(pointer)
            elif pointer in lifter.reloc_vas and not code_end(pointer) and pointer not in referenced_tables:
                entries = relocated_code_slots(pointer)
                referenced_tables[pointer] = entries
                if len(entries) >= 2:
                    targets.extend(entries)

    def mark(instructions):
        for ins in instructions:
            offset = ins.address - base
            image[offset] |= 1
            for byte in range(offset + 1, offset + ins.size):
                image[byte] |= 2
            enqueue_pointers(ins)

    before = len(sizes)
    entries = [address for address in entry_points if code_end(address)]
    targets = deque(entries)
    for address, length in sizes.items():
        if not code_end(address):
            continue
        instructions = list(lifter.md.disasm(read_va(address, length), address))
        if instructions and instructions[-1].address + instructions[-1].size == address + length:
            mark(instructions)
            targets.extend(instruction_edges(instructions[-1], table_targets))

    # Read-only PE data also holds one-slot vtables and registered handlers.
    # Chase the traced and explicitly referenced paths first.
    data_roots = set()
    for slot in lifter.reloc_vas:
        if any(start <= slot and slot + 4 <= end for start, end in readonly_data):
            address = int.from_bytes(read_va(slot, 4), 'little')
            if code_end(address):
                data_roots.add(address)
    remaining = deque(sorted(data_roots))
    rejected = {}
    while targets or remaining:
        address = (targets or remaining).popleft()
        limit = code_end(address)
        if not limit or address in sizes or address in rejected:
            continue
        if image[address - base] == 2:
            rejected[address] = 'inside instruction'
            continue
        instructions = []
        reason = None
        for ins in lifter.md.disasm(read_va(address, min(128, limit - address)), address):
            offset = ins.address - base
            if image[offset] == 2 or any(byte & 1 for byte in image[offset + 1:offset + ins.size]):
                reason = 'overlapping instruction'
                break
            mnemonic = ins.mnemonic.split()[-1]
            if mnemonic.startswith(('int', 'iret')) or mnemonic in ('ud2', 'hlt', 'retf', 'ljmp', 'lcall'):
                reason = mnemonic
                break
            try:
                lines = () if mnemonic == 'cpuid' else lifter.translate(ins, set())
            except (NotImplementedError, KeyError) as error:
                reason = str(error) or mnemonic
                break
            if any('TODO' in line or 'unsupported' in line.lower() or 'unimplemented' in line.lower()
                   for line in lines):
                reason = f'unsupported {mnemonic}'
                break
            instructions.append(ins)
            if is_transfer(mnemonic) or ins.address + ins.size in sizes:
                break
        if instructions:
            last = instructions[-1]
            sizes[address] = last.address + last.size - address
            mark(instructions)
            targets.extend(instruction_edges(last, table_targets))
        elif not reason:
            reason = 'invalid instruction'
        if reason:
            failed = instructions[-1].address + instructions[-1].size if instructions else address
            rejected[failed] = reason

    return {'starting_blocks': before, 'entry_points': len(entries), 'added_blocks': len(sizes) - before,
            'readonly_code_pointers': len(data_roots),
            'jump_tables': len(tables), 'unresolved_indirect_jumps': len(indirect),
            'referenced_code_tables': sum(len(entries) >= 2 for entries in referenced_tables.values()),
            'referenced_callbacks': len(callbacks),
            'unresolved_jump_sites': [f'{address:#010x}' for address in sorted(indirect)],
            'rejected': dict(Counter(rejected.values())),
            'rejected_targets': {f'{address:#010x}': rejected[address] for address in sorted(rejected)}}
