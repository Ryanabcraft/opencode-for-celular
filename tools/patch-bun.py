#!/usr/bin/env python3
"""Transplanta o bundle do OpenCode oficial para o Bun Android.

O OpenCode oficial (linux-arm64) é um executável standalone do Bun:
runtime glibc + payload (o app inteiro) numa seção ELF `.bun`.
O Bun tem build oficial para Android (bionic), mas o OpenCode não
publica binário Android. Este script pega o payload do binário
oficial e injeta no Bun Android da MESMA versão — é o mesmo layout
que o `bun build --compile --target=bun-linux-aarch64-android` gera
(seção `.bun` crescendo o segmento RW, Bun >= 1.3.14).

Uso: patch-bun.py <opencode-oficial> <bun-android> <saida>
"""
import struct
import sys

PAGE = {183: 0x10000, 62: 0x1000}  # alinhamento que o Bun usa no ELF, por arch
PT_LOAD = 1
PF_W = 2
SHT_NOBITS = 8


def align_up(v, a):
    return (v + a - 1) & ~(a - 1)


class Elf:
    """Parser mínimo de ELF64 little-endian (aarch64)."""

    def __init__(self, data):
        if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            raise ValueError("não é ELF64 little-endian")
        self.machine = struct.unpack_from("<H", data, 18)[0]
        if self.machine not in PAGE:
            raise ValueError("arch não suportada (só aarch64 e x86_64)")
        self.data = data
        self.phoff, self.shoff = struct.unpack_from("<QQ", data, 32)
        self.phentsize, self.phnum = struct.unpack_from("<HH", data, 54)
        self.shentsize, self.shnum = struct.unpack_from("<HH", data, 58)
        self.shstrndx = struct.unpack_from("<H", data, 62)[0]

    def phdr(self, i):
        return list(struct.unpack_from("<IIQQQQQQ", self.data, self.phoff + i * self.phentsize))

    def write_phdr(self, i, p):
        struct.pack_into("<IIQQQQQQ", self.data, self.phoff + i * self.phentsize, *p)

    def shdr(self, i):
        return list(struct.unpack_from("<IIQQQQIIQQ", self.data, self.shoff + i * self.shentsize))

    def write_shdr(self, i, s):
        struct.pack_into("<IIQQQQIIQQ", self.data, self.shoff + i * self.shentsize, *s)

    def section(self, name):
        strtab = self.shdr(self.shstrndx)
        for i in range(self.shnum):
            s = self.shdr(i)
            start = strtab[4] + s[0]
            end = self.data.find(b"\x00", start)
            if self.data[start:end] == name:
                return i, s
        return None, None


def extract_payload(opencode):
    """Payload = conteúdo da seção .bun depois do u64 de tamanho."""
    elf = Elf(opencode)
    _, bun = elf.section(b".bun")
    if bun is None:
        raise ValueError("binário oficial sem seção .bun (formato mudou?)")
    off, size = bun[4], bun[5]
    length = struct.unpack_from("<Q", opencode, off)[0]
    if not 0 < length <= size - 8:
        raise ValueError(f"tamanho de payload inválido: {length}")
    return bytes(opencode[off + 8 : off + 8 + length])


def inject(bun_android, payload):
    data = bytearray(bun_android)
    elf = Elf(data)
    bun_idx, bun = elf.section(b".bun")
    if bun is None:
        raise ValueError("Bun Android sem seção .bun")
    bun_slot = bun[4]  # onde o runtime lê o endereço do payload

    rw_idx = rw = None
    max_vaddr_end = 0
    for i in range(elf.phnum):
        p = elf.phdr(i)
        if p[0] != PT_LOAD:
            continue
        max_vaddr_end = max(max_vaddr_end, p[3] + p[6])
        if p[1] & PF_W and rw is None:
            rw_idx, rw = i, p
    if rw is None:
        raise ValueError("Bun Android sem segmento RW")

    # Payload mora depois de todos os LOAD, dentro do RW estendido.
    page = PAGE[elf.machine]
    new_vaddr = align_up(max_vaddr_end, page)
    new_offset = rw[2] + (new_vaddr - rw[3])
    content_size = 8 + len(payload)
    aligned_size = align_up(content_size, page)

    # Tudo que estava depois do RW em arquivo (headers de seção etc.)
    # precisa andar para depois do payload: esse trecho vira BSS
    # file-backed dentro do segmento estendido.
    tail_start = rw[2] + rw[5]
    tail = bytes(data[tail_start:])
    tail_dst = new_offset + aligned_size
    if not tail_start <= elf.shoff < len(data):
        raise ValueError("tabela de seções fora da cauda realocável")

    data.extend(b"\x00" * (tail_dst + len(tail) - len(data)))
    data[tail_dst : tail_dst + len(tail)] = tail
    data[tail_start:new_offset] = b"\x00" * (new_offset - tail_start)

    struct.pack_into("<Q", data, new_offset, len(payload))
    data[new_offset + 8 : new_offset + content_size] = payload
    # O runtime dereferencia este slot para achar o payload.
    struct.pack_into("<Q", data, bun_slot, new_vaddr)

    shift = tail_dst - tail_start
    struct.pack_into("<Q", data, 40, elf.shoff + shift)
    elf.shoff += shift
    for i in range(elf.shnum):
        s = elf.shdr(i)
        if i == bun_idx:
            s[3], s[4], s[5] = new_vaddr, new_offset, content_size
        elif s[1] != SHT_NOBITS and tail_start <= s[4] < tail_start + len(tail):
            s[4] += shift
        elf.write_shdr(i, s)

    rw[5] = rw[6] = (new_vaddr - rw[3]) + aligned_size
    elf.write_phdr(rw_idx, rw)
    return bytes(data)


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 2
    official, bun_android, out = sys.argv[1:4]
    payload = extract_payload(open(official, "rb").read())
    print(f"payload do OpenCode oficial: {len(payload):,} bytes")
    result = inject(open(bun_android, "rb").read(), payload)
    # Confere o transplante relendo o payload do binário gerado.
    if extract_payload(result) != payload:
        raise ValueError("verificação falhou: payload não bate após o transplante")
    with open(out, "wb") as f:
        f.write(result)
    print(f"ok: {out} ({len(result):,} bytes), payload conferido")
    return 0


if __name__ == "__main__":
    sys.exit(main())
