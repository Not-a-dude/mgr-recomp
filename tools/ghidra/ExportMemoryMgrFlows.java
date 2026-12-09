// Export direct instruction flows for relocation of the 21 MemoryMgr exports.
//@category Recomp

import java.io.PrintWriter;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;

public class ExportMemoryMgrFlows extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length != 2) {
      throw new IllegalArgumentException("Usage: ExportMemoryMgrFlows.java functions.tsv flows.tsv");
    }
    int count = 0;
    List<String> rows = Files.readAllLines(Path.of(args[0]));
    try (PrintWriter out = new PrintWriter(args[1])) {
      out.println("entry\tsource\tbytes\tflow_type\ttarget");
      for (String line : rows.subList(1, rows.size())) {
        String[] fields = line.split("\t");
        Address entry = toAddr(fields[0]);
        Function function = currentProgram.getFunctionManager().getFunctionAt(entry);
        if (function == null) throw new IllegalStateException("Missing function " + entry);
        InstructionIterator instructions = currentProgram.getListing()
            .getInstructions(function.getBody(), true);
        while (instructions.hasNext()) {
          Instruction instruction = instructions.next();
          for (Address target : instruction.getFlows()) {
            if (!target.isMemoryAddress()) continue;
            StringBuilder bytes = new StringBuilder();
            for (byte value : instruction.getBytes()) {
              bytes.append(String.format("%02X", value & 0xff));
            }
            out.printf("%08X\t%08X\t%s\t%s\t%08X%n",
                entry.getOffset(), instruction.getAddress().getOffset(), bytes,
                instruction.getFlowType(), target.getOffset());
            count++;
          }
        }
      }
    }
    println("ExportMemoryMgrFlows: " + count + " direct flow edges");
  }
}
