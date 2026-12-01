// Define only bounded SYSINIT routines in a private copy of the existing project.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.symbol.SourceType;
import com.google.gson.*;
import java.nio.file.*;
public class ExpandSysinit extends GhidraScript {
    protected void run() throws Exception {
        long[][] windows={{0xffffffff80cc30f0L,0xffffffff80cc3a84L},
                          {0xffffffff8074c060L,0xffffffff8074c23fL}};
        JsonArray report=new JsonArray();
        for(long[] window:windows){
            Address at=toAddr(window[0]);AddressSet body=new AddressSet(at,toAddr(window[1]-1));
            new DisassembleCommand(at,body,true).applyTo(currentProgram,monitor);
            Function function=getFunctionAt(at);
            if(function==null)function=currentProgram.getFunctionManager().createFunction(
                "analyst_"+Long.toUnsignedString(window[0],16),at,body,SourceType.USER_DEFINED);
            if(function==null)throw new Exception("Missing function "+at);
            JsonObject item=new JsonObject();item.addProperty("entry",at.toString());
            item.addProperty("body",function.getBody().toString());
            item.addProperty("explicit_analysis_bound_not_original_symbol",true);report.add(item);
        }
        Files.writeString(Paths.get(getScriptArgs()[0]),new GsonBuilder().setPrettyPrinting().create().toJson(report));
    }
}
