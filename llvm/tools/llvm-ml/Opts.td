include "llvm/Option/OptParser.td"

// For LLVM-specific options, we prefer a two-dash prefix, but accept one for
// compatibility with llvm-mc. For clear separation from ML.EXE compatible
// options, slash is not accepted.
class LLVMFlag<string name> : Flag<["--", "-"], name>;
class LLVMJoined<string name> : Joined<["--", "-"], name>;
class LLVMJoinedOrSeparate<string name> : JoinedOrSeparate<["--", "-"], name>;
class LLVMSeparate<string name> : Separate<["--", "-"], name>;
class LLVMCommaJoined<string name> : CommaJoined<["--", "-"], name>;

def ml_Group : OptionGroup<"<ml options>">,
               HelpText<"ML.EXE COMPATIBILITY OPTIONS">;
class MLFlag<string name> : Flag<["/", "-"], name>, Group<ml_Group>;
class MLJoined<string name> : Joined<["/", "-"], name>, Group<ml_Group>;
class MLJoinedOrSeparate<string name> : JoinedOrSeparate<["/", "-"], name>,
                                        Group<ml_Group>;
class MLSeparate<string name> : Separate<["/", "-"], name>, Group<ml_Group>;

def unsupported_Group : OptionGroup<"unsupported">, Flags<[HelpHidden]>,
                        HelpText<"UNSUPPORTED ML.EXE COMPATIBILITY OPTIONS">;
class UnsupportedFlag<string name> : Flag<["/", "-"], name>,
                                     Group<unsupported_Group>;
class UnsupportedJoined<string name> : Joined<["/", "-"], name>,
                                       Group<unsupported_Group>;
class UnsupportedJoinedOrSeparate<string name> :
        JoinedOrSeparate<["/", "-"], name>, Group<unsupported_Group>;
class UnsupportedSeparate<string name> : Separate<["/", "-"], name>,
                                         Group<unsupported_Group>;

def bitness : LLVMJoined<"m">, Values<"32,64">,
              HelpText<"Target platform (x86 or x86-64)">;
def as_lex : LLVMFlag<"as-lex">,
             HelpText<"Lex tokens from a file without assembling">;
def debug : LLVMFlag<"debug">, Flags<[HelpHidden]>,
            HelpText<"Enable debug output">;
def debug_only : LLVMCommaJoined<"debug-only=">, Flags<[HelpHidden]>,
                 HelpText<"Enable a specific type of debug output (comma "
                          "separated list of types)">;
def fatal_warnings : LLVMFlag<"fatal-warnings">,
                     HelpText<"Treat warnings as errors">;
def filetype : LLVMJoined<"filetype=">, Values<"obj,s,null">,
               HelpText<"Emit a file with the given type">;
def output_att_asm : LLVMFlag<"output-att-asm">,
                     HelpText<"Use ATT syntax for output assembly">;
def show_encoding : LLVMFlag<"show-encoding">,
                    HelpText<"Show instruction encodings in output assembly">;
def show_inst : LLVMFlag<"show-inst">,
                HelpText<"Show internal instruction representation in output "
                         "assembly">;
def show_inst_operands : LLVMFlag<"show-inst-operands">,
                         HelpText<"Show instructions operands as parsed">;
def print_imm_hex : LLVMFlag<"print-imm-hex">,
                    HelpText<"Prefer hex format for immediate values in output "
                             "assembly">;
def preserve_comments : LLVMFlag<"preserve-comments">,
                        HelpText<"Preserve comments in output assembly">;
def save_temp_labels : LLVMFlag<"save-temp-labels">,
                       HelpText<"Don't discard temporary labels">;
def timestamp : LLVMJoined<"timestamp=">,
                HelpText<"Specify the assembly timestamp (used for @Date and "
                         "@Time built-ins)">;
def utc : LLVMFlag<"utc">,
          HelpText<"Render @Date and @Time built-ins in GMT/UTC">;
def gmtime : LLVMFlag<"gmtime">, Alias<utc>;

def help : MLFlag<"?">,
           HelpText<"Display available options">;
def help_long : MLFlag<"help">, Alias<help>;
def assemble_only : MLFlag<"c">, HelpText<"Assemble only; do not link">;
def define : MLJoinedOrSeparate<"D">, MetaVarName<"<macro>=<value>">,
             HelpText<"Define <macro> to <value> (or blank if <value> "
                      "omitted)">;
def no_logo : MLFlag<"nologo">, HelpText<"">;
def quiet : MLFlag<"quiet">, HelpText<"">;
def output_file : MLJoinedOrSeparate<"Fo">, HelpText<"Names the output file">;
def include_path : MLJoinedOrSeparate<"I">,
                   HelpText<"Sets path for include files">;
def safeseh : MLFlag<"safeseh">,
              HelpText<"Mark resulting object files as either containing no "
                       "exception handlers or containing exception handlers "
                       "that are all declared with .SAFESEH. Only available in "
                       "32-bit.">;
def unwindv3 : MLFlag<"unwindv3">,
               HelpText<"Use V3 unwind information format for x64 exception "
                        "handling.">;
def assembly_file : MLJoinedOrSeparate<"Ta">,
                    HelpText<"Assemble source file with the given name. Used "
                             "if the filename begins with a forward slash.">;
def error_on_warning : MLFlag<"WX">, Alias<fatal_warnings>;
def parse_only : MLFlag<"Zs">, HelpText<"Run a syntax-check only">,
                 Alias<filetype>, AliasArgs<["null"]>;
def ignore_include_envvar : MLFlag<"X">,
                            HelpText<"Ignore the INCLUDE environment variable">;

def coff_object_file : MLFlag<"coff">,
                       HelpText<"Generate a COFF object file (the default)">;
def preserve_identifier_case : MLFlag<"Cp">,
                               HelpText<"Preserve the case of all user "
                                        "identifiers (OPTION CASEMAP:NONE)">;
def uppercase_identifiers : MLFlag<"Cu">,
                            HelpText<"Map all identifiers to upper case "
                                     "(OPTION CASEMAP:ALL)">;
def preserve_extern_case : MLFlag<"Cx">,
                           HelpText<"Preserve the case of public and extern "
                                    "symbols (OPTION CASEMAP:NOTPUBLIC)">;
def pascal_conventions : MLFlag<"Gc">,
                         HelpText<"Use Pascal conventions (OPTION "
                                  "LANGUAGE:PASCAL)">;
def c_conventions : MLFlag<"Gd">,
                    HelpText<"Use C conventions (OPTION LANGUAGE:C)">;
def stdcall_conventions : MLFlag<"Gz">,
                          HelpText<"Use STDCALL conventions (OPTION "
                                   "LANGUAGE:STDCALL)">;
def stdcall_conventions_upper : MLFlag<"GZ">, Alias<stdcall_conventions>;
def structure_packing : MLJoined<"Zp">, MetaVarName<"<n>">,
                        HelpText<"Pack structures on an <n>-byte boundary "
                                 "(OPTION FIELDALIGN:<n>; 8 if omitted)">;
def export_all_symbols : MLFlag<"Zf">, HelpText<"Make all symbols public">;
def enable_m510_option : MLFlag<"Zm">,
                         HelpText<"Enable OPTION M510 (accepted, no effect)">;
def warning_level : MLJoined<"W">, MetaVarName<"<level>">,
                    HelpText<"Set the warning level; /W0 disables warnings">;
def no_warnings : MLFlag<"w">, HelpText<"Same as /W0 /WX">;
def executable_file : MLJoinedOrSeparate<"Fe">,
                      HelpText<"Link, and name the executable file">;
def stacksize : MLSeparate<"F">, MetaVarName<"<hex>">,
                HelpText<"Link with the given stack size (hexadecimal)">;
def linker_map_file : MLJoined<"Fm">,
                      HelpText<"Link, and create a linker map file">;
def alternate_linker : MLJoined<"Bl">,
                       HelpText<"Link with the given linker instead of "
                                "lld-link">;
def link : Option<["/", "-"], "link", KIND_REMAINING_ARGS>, Group<ml_Group>,
           HelpText<"Link, passing the remaining arguments to the linker">;

def line_number_info : MLFlag<"Zd">,
                       HelpText<"Generate CodeView line-number information">;
def codeview_info : MLFlag<"Zi">,
                    HelpText<"Generate CodeView line numbers and symbols">;

def errorreport : UnsupportedJoined<"ERRORREPORT">, HelpText<"">;
def source_browser_file : UnsupportedJoined<"Fr">, HelpText<"">;
def extended_source_browser_file : UnsupportedJoined<"FR">, HelpText<"">;

def listing_file : MLJoined<"Fl">, MetaVarName<"<file>">,
                   HelpText<"Write a listing file (<source>.lst if no name)">;
def listing_file_alias : MLJoined<"FI">, Alias<listing_file>,
                         Flags<[HelpHidden]>;
def full_listing : MLFlag<"Sa">,
                   HelpText<"List all available information">;
def first_pass_listing : MLFlag<"Sf">,
                         HelpText<"Add a first-pass listing (same as the "
                                  "final listing in this one-pass assembler)">;
def generated_listing : MLFlag<"Sg">,
                        HelpText<"List code generated by directives">;
def listing_width : MLJoinedOrSeparate<"Sl">, MetaVarName<"<width>">,
                    HelpText<"Set the line width of the listing">;
def listing_width_alias : MLJoinedOrSeparate<"SI">, Alias<listing_width>,
                          Flags<[HelpHidden]>;
def listing_without_symbols : MLFlag<"Sn">,
                              HelpText<"Omit the symbol table from the "
                                       "listing">;
def listing_page_length : MLJoinedOrSeparate<"Sp">, MetaVarName<"<length>">,
                          HelpText<"Set the page length of the listing">;
def listing_subtitle : MLJoinedOrSeparate<"Ss">, MetaVarName<"<text>">,
                       HelpText<"Set the subtitle of the listing">;
def listing_title : MLJoinedOrSeparate<"St">, MetaVarName<"<text>">,
                    HelpText<"Set the title of the listing">;
def listing_false_conditionals : MLFlag<"Sx">,
                                 HelpText<"List false conditional blocks">;
def output_preprocessed : MLFlag<"EP">,
                          HelpText<"Write the preprocessed source to standard "
                                   "output">;
def extern_name_limit : MLJoinedOrSeparate<"H">, MetaVarName<"<number>">,
                        HelpText<"Limit external names to <number> "
                                 "characters">;
def omf_object_file : MLFlag<"omf">,
                      HelpText<"Generate an OMF object file (32-bit only)">;
def fp_emulator_fixups : MLFlag<"FPi">,
                         HelpText<"Generate floating-point emulator fixups "
                                  "for 16-bit code">;
def tiny_model_support : MLFlag<"AT">,
                         HelpText<"Tiny memory model: link a .COM file">;
