// Targeted local analysis, never executes the ELF or applies relocations.
// Function labels below are analyst labels by original VA, not Sony symbols.
import ghidra.app.script.GhidraScript;
import ghidra.app.cmd.disassemble.DisassembleCommand;
import ghidra.program.model.address.*;
import ghidra.program.model.listing.*;
import ghidra.program.model.mem.*;
import java.nio.file.*;
import java.security.MessageDigest;
import com.google.gson.*;

public class PrepareGlobe extends GhidraScript {
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        byte[] source = Files.readAllBytes(Paths.get(args[0]));
        JsonObject manifest = JsonParser.parseString(Files.readString(Paths.get(args[1]))).getAsJsonObject();
        Memory memory = currentProgram.getMemory();
        JsonArray verified = new JsonArray();
        for (JsonElement element : manifest.getAsJsonArray("loads")) {
            JsonObject row = element.getAsJsonObject();
            long va = Long.parseUnsignedLong(row.get("vaddr").getAsString());
            int offset = row.get("offset").getAsInt();
            int size = row.get("filesz").getAsInt();
            byte[] observed = new byte[size];
            int read = memory.getBytes(toAddr(va), observed);
            if (read != size) throw new Exception("Incomplete mapped PT_LOAD " + Long.toHexString(va));
            for (int i=0; i<size; i++) if (observed[i] != source[offset+i])
                throw new Exception("PT_LOAD byte mismatch " + Long.toHexString(va+i));
            MessageDigest hash = MessageDigest.getInstance("SHA-256");
            String digest = java.util.HexFormat.of().formatHex(hash.digest(observed));
            if (!digest.equals(row.get("sha256").getAsString())) throw new Exception("PT_LOAD hash mismatch");
            JsonObject result = new JsonObject();
            result.addProperty("va", Long.toUnsignedString(va,16));
            result.addProperty("bytes", size);
            result.addProperty("sha256", digest);
            verified.add(result);
        }
        // Explicit windows from independently decoded original compiler prologues.
        // No whole-image auto-analysis or call-graph sweep.
        long[][] windows = {
            {0xffffffff80a19c30L,0xffffffff80a1a020L},
            {0xffffffff80bcde40L,0xffffffff80bce140L},
            {0xffffffff808c47f0L,0xffffffff808c4a8fL},
            {0xffffffff808c4a90L,0xffffffff808c4aedL},
            {0xffffffff80bc9030L,0xffffffff80bc90f0L},
            {0xffffffff80bc9dd0L,0xffffffff80bca020L},
            {0xffffffff80aa3480L,0xffffffff80aa4540L}
        };
        JsonArray functions = new JsonArray();
        for (long[] window : windows) {
            Address entry = toAddr(window[0]);
            AddressSet bound = new AddressSet(entry,toAddr(window[1]-1));
            DisassembleCommand command = new DisassembleCommand(entry,bound,true);
            if (!command.applyTo(currentProgram,monitor)) throw new Exception("Disassembly failed: " + entry);
            Function function = createFunction(entry,"analyst_"+Long.toUnsignedString(window[0],16));
            if (function == null) function = getFunctionAt(entry);
            if (function == null) throw new Exception("Function creation failed: " + entry);
            JsonObject result = new JsonObject();
            result.addProperty("entry",entry.toString());
            result.addProperty("body",function.getBody().toString());
            result.addProperty("analyst_label",function.getName());
            JsonArray instructions = new JsonArray();
            InstructionIterator iterator = currentProgram.getListing().getInstructions(function.getBody(),true);
            while (iterator.hasNext()) {
                Instruction instruction = iterator.next();
                JsonObject item = new JsonObject();
                item.addProperty("rip",instruction.getAddress().toString());
                item.addProperty("bytes_hex",java.util.HexFormat.of().formatHex(instruction.getBytes()));
                item.addProperty("assembly",instruction.toString());
                JsonArray flows = new JsonArray();
                for (Address address : instruction.getFlows()) flows.add(address.toString());
                item.add("flows",flows);
                JsonArray references = new JsonArray();
                for (ghidra.program.model.symbol.Reference reference : instruction.getReferencesFrom()) {
                    JsonObject ref = new JsonObject();
                    ref.addProperty("to",reference.getToAddress().toString());
                    ref.addProperty("type",reference.getReferenceType().toString());
                    references.add(ref);
                }
                item.add("references",references);
                instructions.add(item);
            }
            result.add("instructions",instructions);
            functions.add(result);
        }
        JsonObject report = new JsonObject();
        report.addProperty("program_sha256",currentProgram.getExecutableSHA256());
        report.addProperty("image_base",currentProgram.getImageBase().toString());
        report.addProperty("language",currentProgram.getLanguageID().toString());
        report.addProperty("whole_program_auto_analysis",false);
        report.add("verified_loads",verified);
        report.add("targeted_functions",functions);
        Files.writeString(Paths.get(args[2]),new GsonBuilder().setPrettyPrinting().create().toJson(report));
        println("Verified original PT_LOADs and prepared " + functions.size() + " bounded functions");
    }
}
