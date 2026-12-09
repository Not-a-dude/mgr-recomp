// Keep code discovery while skipping expensive whole-image decompiler passes.
//@category Recomp

import ghidra.app.script.GhidraScript;

public class LeanCatalogAnalysis extends GhidraScript {
  private static final String[] DISABLED = {
      "Stack",
      "Decompiler Parameter ID",
      "Decompiler Switch Analysis",
      "Call Convention ID",
      "Variadic Function Signature Override",
      "Shared Return Calls"
  };

  @Override
  protected void run() throws Exception {
    for (String name : DISABLED) {
      try {
        setAnalysisOption(currentProgram, name, "false");
        println("LeanCatalogAnalysis: disabled " + name);
      } catch (IllegalArgumentException e) {
        println("LeanCatalogAnalysis: unavailable option " + name);
      }
    }
  }
}
