// Analyze only explicitly selected entry addresses in an imported Program.
//@category Recomp

import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;

public class SeedRecompFunctions extends GhidraScript {
  @Override
  protected void run() throws Exception {
    for (String value : getScriptArgs()) {
      Address address = toAddr(value);
      if (!currentProgram.getMemory().contains(address)) {
        throw new IllegalArgumentException("Address outside image: " + value);
      }
      if (!disassemble(address)) {
        throw new IllegalStateException("Disassembly failed: " + value);
      }
      Function function = createFunction(address, null);
      if (function == null) {
        throw new IllegalStateException("Function creation failed: " + value);
      }
      println("SeedRecompFunctions: " + function.getEntryPoint() + " " +
          function.getName(true) + " " + function.getBody().getNumAddresses() +
          " code bytes");
    }
  }
}
