// Extend a copy of the existing analyzed Program; never reimport original ELF.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import com.google.gson.*;
import java.nio.file.*;
public class ExpandMpbs extends GhidraScript {
    protected void run() throws Exception {
        long[][] windows={{0xffffffff80494200L,0xffffffff80494280L},
            {0xffffffff808c44b0L,0xffffffff808c44e3L},
            {0xffffffff808c44f0L,0xffffffff808c451cL},
            {0xffffffff808c4510L,0xffffffff808c451cL},
            {0xffffffff807b6d00L,0xffffffff807b6d69L},
            {0xffffffff80c870d0L,0xffffffff80c87200L},
            {0xffffffff80bc8ea0L,0xffffffff80bc8f10L}};
        JsonArray report=new JsonArray();
        for(long[] window:windows){
            Function old=getFunctionAt(toAddr(window[0]));
            if(old!=null && old.getName().startsWith("analyst_"))
                currentProgram.getFunctionManager().removeFunction(toAddr(window[0]));
        }
        for(long[] window:windows){
            Address at=toAddr(window[0]);
            if(!new DisassembleCommand(at,new AddressSet(at,toAddr(window[1]-1)),true).applyTo(currentProgram,monitor))throw new Exception("Disassemble failed");
            Function function=getFunctionAt(at);
            if(function==null)function=createFunction(at,"analyst_"+Long.toUnsignedString(window[0],16));
            if(function==null)throw new Exception("Missing function "+at);
            JsonObject item=new JsonObject();item.addProperty("entry",at.toString());
            item.addProperty("body",function.getBody().toString());
            item.addProperty("window_is_analysis_bound_not_original_symbol",true);report.add(item);
        }
        Files.writeString(Paths.get(getScriptArgs()[0]),new GsonBuilder().setPrettyPrinting().create().toJson(report));
    }
}
