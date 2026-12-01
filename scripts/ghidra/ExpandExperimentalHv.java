// Targeted extension of a copied Program, never original ELF or base project.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import com.google.gson.*;
import java.nio.file.*;
public class ExpandExperimentalHv extends GhidraScript {
    protected void run() throws Exception {
        long[][] windows={{0xffffffff80dc24d0L,0xffffffff80dc24e5L},
            {0xffffffff80dc24f0L,0xffffffff80dc2502L},
            {0xffffffff8050b570L,0xffffffff8050b6f0L},
            {0xffffffff807fa780L,0xffffffff807fa806L},
            {0xffffffff8050b6f0L,0xffffffff8050b810L}};
        JsonArray result=new JsonArray();
        for(long[] w:windows){
            Address at=toAddr(w[0]);
            if(!new DisassembleCommand(at,new AddressSet(at,toAddr(w[1]-1)),true).applyTo(currentProgram,monitor))throw new Exception("Disassemble failed "+at);
            Function f=getFunctionAt(at);
            if(f==null)f=createFunction(at,"analyst_hv_"+Long.toUnsignedString(w[0],16));
            if(f==null)throw new Exception("Function not created "+at);
            JsonObject row=new JsonObject();row.addProperty("entry",at.toString());row.addProperty("body",f.getBody().toString());
            row.addProperty("analysis_window_end_exclusive",toAddr(w[1]).toString());row.addProperty("original_symbol_claimed",false);result.add(row);
        }
        Files.writeString(Paths.get(getScriptArgs()[0]),new GsonBuilder().setPrettyPrinting().create().toJson(result));
    }
}
