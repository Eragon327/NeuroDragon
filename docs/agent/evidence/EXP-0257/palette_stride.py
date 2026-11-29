import struct,mmap,capstone
with open('E:/LeviLauncher/Instances/1.26.51.01/Minecraft.Windows.exe','rb') as f:
 b=mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ); h=struct.unpack_from('<I',b,60)[0]; n=struct.unpack_from('<H',b,h+6)[0]; opt=struct.unpack_from('<H',b,h+20)[0]; rva=0x5eaac40
 for j in range(n):
  o=h+24+opt+j*40; size,addr,raw,off=struct.unpack_from('<IIII',b,o+8)
  if addr<=rva<addr+raw:
   start=off+rva-addr
   for i in capstone.Cs(capstone.CS_ARCH_X86,capstone.CS_MODE_64).disasm(b[start:start+512],rva):
    print(hex(i.address),i.mnemonic,i.op_str)
    if i.mnemonic=='ret':break
