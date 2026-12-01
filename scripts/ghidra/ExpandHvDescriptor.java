// Extend a separate project copy only, with two instruction-verified functions.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
public class ExpandHvDescriptor extends GhidraScript {
    protected void run() throws Exception {
        long[][] windows={{0xffffffff80aa59a0L,0xffffffff80aa5a51L},
                          {0xffffffff80494140L,0xffffffff80494182L},
                          {0xffffffff8050b6f0L,0xffffffff8050b8f1L}};
        for(long[] w:windows){
            Address at=toAddr(w[0]);
            if(!new DisassembleCommand(at,new AddressSet(at,toAddr(w[1]-1)),true).applyTo(currentProgram,monitor))throw new Exception("Disassembly failed");
            // Entry disassembly can stop at already decoded instructions. Decode
            // every instruction in these independently checked, data-free windows.
            Address cursor=at;
            while(cursor.compareTo(toAddr(w[1]))<0){
                if(getInstructionAt(cursor)==null && !new DisassembleCommand(cursor,new AddressSet(cursor,toAddr(w[1]-1)),true).applyTo(currentProgram,monitor))throw new Exception("Tail disassembly failed "+cursor);
                if(getInstructionAt(cursor)==null)throw new Exception("Instruction missing "+cursor);
                cursor=getInstructionAt(cursor).getMaxAddress().add(1);
            }
            if(getFunctionAt(at)==null && createFunction(at,"analyst_descriptor_"+Long.toUnsignedString(w[0],16))==null)throw new Exception("Function creation failed");
            // The old targeted mailbox body ended at b810. Include its original
            // polling/error/return tail, verified against ELF bytes through b8f0.
            getFunctionAt(at).setBody(new AddressSet(at,toAddr(w[1]-1)));
        }
    }
}
