{
  "variables": {
    # which kernel to link/import: tiny_full (default) or tiny_nano (the
    # trimmed build, docs/00 M10). Override with
    #   npx node-gyp rebuild --kernel=tiny_nano
    "kernel%": "tiny_full"
  },
  "targets": [
    {
      "target_name": "tiny_blink",
      "sources": ["src/addon.cc"],
      "include_dirs": ["tiny"],
      "defines": ["NAPI_DISABLE_CPP_EXCEPTIONS", "NOMINMAX"],
      "libraries": ["<(module_root_dir)/tiny/<(kernel).lib"],
      "cflags!": ["-fno-exceptions"],
      "cflags_cc!": ["-fno-exceptions"],
      "msvs_settings": {
        "VCCLCompilerTool": {
          "ExceptionHandling": 1,
          "RuntimeLibrary": 0,
          "AdditionalOptions": ["/utf-8", "/wd4267", "/wd4244"],
          "WholeProgramOptimization": "false"
        },
        "VCLinkerTool": {
          "LinkTimeCodeGeneration": 0
        }
      },
      "conditions": [
        ["OS=='win'", {
          "configurations": {
            "Debug": {
              "msvs_settings": {
                "VCCLCompilerTool": { "RuntimeLibrary": 1 }
              }
            }
          }
        }]
      ]
    }
  ]
}
