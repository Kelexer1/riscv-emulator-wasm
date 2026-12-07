#ifdef __EMSCRIPTEN__

#include "api_assembler.h"
#include "api_debugger.h"
#include "api_disassembler.h"
#include "api_emulator.h"
#include "elf32_load.h"
#include "elf32.h"
#include "elf_emit.h"
#include "loader.h"
#include "memory.h"
#include "second_pass.h"
#include <emscripten.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXPORT EMSCRIPTEN_KEEPALIVE

static char wasm_input_buffer[4096];
static size_t wasm_input_length;
static size_t wasm_input_position;
static char wasm_output_buffer[16384];
static size_t wasm_output_length;

EXPORT void wasm_input_reset(void) {
  wasm_input_length = 0;
  wasm_input_position = 0;
}

EXPORT void wasm_input_feed(const char* input) {
  if (!input)
    return;
  size_t remaining = sizeof(wasm_input_buffer) - wasm_input_length;
  size_t input_length = strlen(input);
  if (input_length > remaining)
    input_length = remaining;
  memcpy(wasm_input_buffer + wasm_input_length, input, input_length);
  wasm_input_length += input_length;
}

static int wasm_read_char(void* context) {
  (void)context;
  if (wasm_input_position >= wasm_input_length)
    return EOF;
  return (unsigned char)wasm_input_buffer[wasm_input_position++];
}

static int wasm_write_output(void* context, const char* text, size_t length) {
  (void)context;
  size_t remaining = sizeof(wasm_output_buffer) - wasm_output_length - 1;
  if (length > remaining)
    length = remaining;
  memcpy(wasm_output_buffer + wasm_output_length, text, length);
  wasm_output_length += length;
  wasm_output_buffer[wasm_output_length] = '\0';
  return 1;
}

EXPORT char* wasm_output_take(void) {
  char* output = malloc(wasm_output_length + 1);
  if (!output)
    return NULL;
  memcpy(output, wasm_output_buffer, wasm_output_length + 1);
  wasm_output_length = 0;
  wasm_output_buffer[0] = '\0';
  return output;
}

static void attach_wasm_io(DebuggerState* dbg) {
  dbg->prog->io = (ProgramIO){
    .context = NULL,
    .read_char = wasm_read_char,
    .write = wasm_write_output,
  };
}

static char* dup_n(const char* s, size_t n) {
  char* out = malloc(n + 1);
  if (!out)
    return NULL;
  memcpy(out, s, n);
  out[n] = '\0';
  return out;
}

/*
 * The assembler and emulator are separate repos now, and the only thing that crosses between
 * them is an ELF32 image. DebuggerState no longer holds an AssembledProgram -- it holds a
 * `const Elf32Image*`, whose segment/symbol pointers point into raw ELF bytes that must stay
 * alive for as long as the session does (debugger_reset() re-reads them at any later point).
 * The ELF format also has no room for source-line info, so line-based breakpoints/stepping
 * still need the original AssembledProgram from assemble(). This wrapper keeps both alive.
 * DebuggerState is the first member so a WasmSession* doubles as the DebuggerState* handed to
 * JS, and is cast back here only where the extra fields are needed.
 */
typedef struct {
  DebuggerState dbg;
  AssembledProgram* prog_source;
  Elf32Image image;
  uint8_t* elf_buf;
} WasmSession;

static uint32_t session_counter = 0;
static int decode_table_ready = 0;

EXPORT DebuggerState* wasm_session_open(const char* src) {
  // binary_to_instruction() reads from a static decode table that init_decode_table() must
  // populate first; nothing in the module does this automatically outside main()'s CLI entry
  // point, so every instruction fails to decode until this has run once.
  if (!decode_table_ready) {
    init_decode_table();
    decode_table_ready = 1;
  }

  char* copy = strdup(src);
  if (!copy)
    return NULL;

  AssembledProgram* ap = assemble(copy);
  if (!ap)
    return NULL;

  char elf_path[48];
  snprintf(elf_path, sizeof elf_path, "/tmp/wasm_session_%u.elf", session_counter++);
  if (!write_elf_file(ap, elf_path)) {
    free_assembled_program(ap);
    return NULL;
  }

  FILE* f = fopen(elf_path, "rb");
  if (!f || fseek(f, 0, SEEK_END) != 0) {
    if (f)
      fclose(f);
    remove(elf_path);
    free_assembled_program(ap);
    return NULL;
  }

  long size = ftell(f);
  if (size <= 0) {
    fclose(f);
    remove(elf_path);
    free_assembled_program(ap);
    return NULL;
  }
  rewind(f);

  uint8_t* elf_buf = malloc((size_t)size);
  if (!elf_buf || fread(elf_buf, 1, (size_t)size, f) != (size_t)size) {
    fclose(f);
    remove(elf_path);
    free(elf_buf);
    free_assembled_program(ap);
    return NULL;
  }
  fclose(f);
  remove(elf_path);

  WasmSession* session = calloc(1, sizeof *session);
  if (!session || elf32_parse(elf_buf, (size_t)size, &session->image) != ELF32_OK) {
    free(session);
    free(elf_buf);
    free_assembled_program(ap);
    return NULL;
  }

  ProgramState* ps = load_binary(&session->image);
  if (!ps) {
    free(session);
    free(elf_buf);
    free_assembled_program(ap);
    return NULL;
  }

  session->prog_source = ap;
  session->elf_buf = elf_buf;
  debugger_init(&session->dbg, ps, &session->image, ap->symbol_table);
  attach_wasm_io(&session->dbg);

  return (DebuggerState*)session;
}

EXPORT void wasm_session_close(DebuggerState* dbg) {
  if (!dbg)
    return;
  WasmSession* session = (WasmSession*)dbg;
  free_loaded_binary(session->dbg.prog);
  free_assembled_program(session->prog_source); // also frees the assembler's symbol table
  free(session->elf_buf);
  free(session);
}

EXPORT int wasm_dbg_reset(DebuggerState* dbg) {
  if (!debugger_reset(dbg))
    return 0;
  attach_wasm_io(dbg);
  return 1;
}
EXPORT int wasm_dbg_is_paused(const DebuggerState* dbg) { return dbg->is_paused; }
EXPORT ProgramState* wasm_dbg_prog(const DebuggerState* d) { return d->prog; }
EXPORT SymbolTable* wasm_dbg_symtab(const DebuggerState* d) { return d->symbol_table; }
EXPORT int wasm_resume(DebuggerState* d) {
  if (!d || !d->prog)
    return 0;
  if (d->prog->status == CPU_HALTED)
    d->prog->status = CPU_RUNNING;
  return 1;
}

EXPORT int wasm_step(DebuggerState* d) { return debugger_step(d); }
EXPORT int wasm_continue(DebuggerState* d) { return debugger_continue(d); }

EXPORT int wasm_run(DebuggerState* d, uint32_t max_steps) {
  DebugStopReason r = STOP_STEP;
  for (uint32_t i = 0; i < max_steps; i++) {
    r = debugger_step(d);
    if (r != STOP_STEP)
      return r;
  }
  return r;
}

EXPORT int wasm_bp_add(DebuggerState* d, uint32_t a) { return debugger_add_breakpoint(d, a); }
EXPORT int wasm_bp_add_sym(DebuggerState* d, const char* s, size_t n) {
  return debugger_add_breakpoint_symbol(d, s, n);
}
EXPORT void wasm_bp_remove(DebuggerState* d, uint32_t a) { debugger_remove_breakpoint(d, a); }
EXPORT int wasm_bp_toggle(DebuggerState* d, uint32_t a, int on) { return debugger_toggle_breakpoint(d, a, on); }
EXPORT int wasm_bp_find(const DebuggerState* d, uint32_t a) { return debugger_find_breakpoint(d, a); }
EXPORT int wasm_bp_count(void) { return MAX_BREAKPOINTS; }
EXPORT int wasm_bp_is_set(const DebuggerState* d, int i) { return d->breakpoints[i].set; }
EXPORT uint32_t wasm_bp_addr(const DebuggerState* d, int i) { return d->breakpoints[i].addr; }
EXPORT int wasm_bp_is_active(const DebuggerState* d, int i) { return d->breakpoints[i].active; }

EXPORT int wasm_wp_add(DebuggerState* d, uint32_t a) { return debugger_add_watchpoint(d, a); }
EXPORT int wasm_wp_add_sym(DebuggerState* d, const char* s, size_t n) {
  return debugger_add_watchpoint_symbol(d, s, n);
}
EXPORT void wasm_wp_remove(DebuggerState* d, uint32_t a) { debugger_remove_watchpoint(d, a); }
EXPORT int wasm_wp_toggle(DebuggerState* d, uint32_t a, int on) { return debugger_toggle_watchpoint(d, a, on); }
EXPORT int wasm_wp_find(const DebuggerState* d, uint32_t a) { return debugger_find_watchpoint(d, a); }
EXPORT int wasm_wp_count(void) { return MAX_WATCHPOINTS; }
EXPORT int wasm_wp_is_set(const DebuggerState* d, int i) { return d->watchpoints[i].set; }
EXPORT uint32_t wasm_wp_addr(const DebuggerState* d, int i) { return d->watchpoints[i].addr; }
EXPORT uint32_t wasm_wp_last_val(const DebuggerState* d, int i) { return d->watchpoints[i].last_val; }
EXPORT int wasm_wp_is_active(const DebuggerState* d, int i) { return d->watchpoints[i].active; }

EXPORT uint32_t wasm_pc(const DebuggerState* d) { return d->prog->pc; }
EXPORT uint32_t wasm_reg(const DebuggerState* d, uint32_t i) { return i < 32 ? d->prog->registers[i] : 0; }
EXPORT int wasm_set_reg(DebuggerState* d, uint32_t i, uint32_t value) {
  if (i == 0 || i >= 32)
    return 0;
  d->prog->registers[i] = value;
  return 1;
}
EXPORT int wasm_cpu_status(const DebuggerState* d) { return d->prog->status; }
EXPORT int wasm_exit_code(const DebuggerState* d) { return d->prog->exit_code; }
EXPORT uint32_t wasm_heap_break(const DebuggerState* d) { return d->prog->heap_break; }
EXPORT uint32_t wasm_stack_limit(const DebuggerState* d) { return d->prog->stack_limit; }

EXPORT int wasm_last_status(const DebuggerState* d) { return d->last_step.status; }
EXPORT uint32_t wasm_last_pc_old(const DebuggerState* d) { return d->last_step.pc_old; }
EXPORT uint32_t wasm_last_pc_new(const DebuggerState* d) { return d->last_step.pc_new; }
EXPORT uint32_t wasm_last_raw(const DebuggerState* d) { return d->last_step.raw; }
EXPORT int wasm_status_is_fault(int s) { return step_status_is_fault((StepStatus)s); }

EXPORT char* wasm_disas_last(DebuggerState* d) {
  return disassemble_instruction(d->last_step.pc_old, &d->last_step.decoded, d->symbol_table);
}

// Unlike wasm_disas_last (tied to the last single-stepped instruction), this disassembles
// whatever is currently at an arbitrary address -- for a disassembly/instruction-listing pane
// that isn't driven by stepping. Returns NULL on an unmapped address or an undecodable word;
// caller owns the returned string and must free() it, same as wasm_disas_last.
EXPORT char* wasm_disas_at(const DebuggerState* d, uint32_t addr) {
  uint32_t raw;
  if (mem_read_u32(&d->prog->pt, addr, &raw) != ACCESS_OK)
    return NULL;

  DecodedInstruction decoded;
  if (!binary_to_instruction(raw, &decoded))
    return NULL;

  return disassemble_instruction(addr, &decoded, d->symbol_table);
}

EXPORT void wasm_print_regs(const DebuggerState* d, uint32_t mask, int fmt) {
  debugger_print_register(d, mask, (NumberFormat)fmt);
  fflush(stdout);
}

EXPORT void wasm_print_mem(const DebuggerState* d, uint32_t addr, uint32_t n, uint32_t sz, int fmt) {
  debugger_print_memory(d, addr, n, sz, (NumberFormat)fmt);
  fflush(stdout);
}

EXPORT void wasm_print_disas(const DebuggerState* d, uint32_t addr, uint32_t words, int fmt) {
  debugger_print_disas(d, addr, words, (NumberFormat)fmt);
  fflush(stdout);
}

EXPORT int wasm_read_mem(const DebuggerState* d, uint32_t addr, uint8_t* out, uint32_t len) {
  for (uint32_t i = 0; i < len; i++) {
    MemoryAccessResult r = mem_read_u8(&d->prog->pt, addr + i, &out[i]);
    if (r != ACCESS_OK)
      return r;
  }
  return ACCESS_OK;
}

EXPORT int wasm_read_u8(const DebuggerState* d, uint32_t addr, uint8_t* out) {
  return mem_read_u8(&d->prog->pt, addr, out);
}

EXPORT uint32_t wasm_read_u8_value(const DebuggerState* d, uint32_t addr) {
  uint8_t value = 0;
  return mem_read_u8(&d->prog->pt, addr, &value) == ACCESS_OK ? value : UINT32_MAX;
}

EXPORT int wasm_read_u32(const DebuggerState* d, uint32_t addr, uint32_t* out) {
  return mem_read_u32(&d->prog->pt, addr, out);
}

EXPORT uint32_t wasm_read_u32_value(const DebuggerState* d, uint32_t addr) {
  uint32_t value = 0;
  return mem_read_u32(&d->prog->pt, addr, &value) == ACCESS_OK ? value : UINT32_MAX;
}

EXPORT int wasm_memory_readable(const DebuggerState* d, uint32_t addr, uint32_t size) {
  if (size == 1) {
    uint8_t value;
    return mem_read_u8(&d->prog->pt, addr, &value) == ACCESS_OK;
  }
  if (size == 4) {
    uint32_t value;
    return mem_read_u32(&d->prog->pt, addr, &value) == ACCESS_OK;
  }
  return 0;
}

EXPORT int wasm_write_u8(DebuggerState* d, uint32_t addr, uint32_t value) {
  uint8_t byte = (uint8_t)value;
  return mem_write_raw(&d->prog->pt, addr, &byte, sizeof byte, MEMORY_READ | MEMORY_WRITE);
}

EXPORT int wasm_write_u16(DebuggerState* d, uint32_t addr, uint32_t value) {
  uint16_t word = (uint16_t)value;
  return mem_write_raw(&d->prog->pt, addr, &word, sizeof word, MEMORY_READ | MEMORY_WRITE);
}

EXPORT int wasm_write_u32(DebuggerState* d, uint32_t addr, uint32_t value) {
  return mem_write_raw(&d->prog->pt, addr, &value, sizeof value, MEMORY_READ | MEMORY_WRITE);
}

EXPORT const char* wasm_mem_result_str(int r) { return mem_access_result_to_str((MemoryAccessResult)r); }

EXPORT uint32_t wasm_text_size(const DebuggerState* d) {
  return (uint32_t)((const WasmSession*)d)->prog_source->text.size;
}
EXPORT uint32_t wasm_data_size(const DebuggerState* d) {
  return (uint32_t)((const WasmSession*)d)->prog_source->data.size;
}
EXPORT uint32_t wasm_bss_size(const DebuggerState* d) {
  return (uint32_t)((const WasmSession*)d)->prog_source->bss.size;
}
EXPORT uint32_t wasm_rodata_size(const DebuggerState* d) {
  return (uint32_t)((const WasmSession*)d)->prog_source->rodata.size;
}
EXPORT uint32_t wasm_entry_offset(const DebuggerState* d) { return ((const WasmSession*)d)->prog_source->entry_offset; }

EXPORT uint32_t wasm_text_base(const DebuggerState* d) {
  const WasmSession* session = (const WasmSession*)d;
  for (size_t i = 0; i < session->image.nsegments; i++) {
    const Elf32LoadSegment* segment = &session->image.segments[i];
    if (segment->flags & PF_X)
      return segment->vaddr;
  }
  return 0;
}

EXPORT int wasm_addr_to_line(const DebuggerState* d, uint32_t addr, uint32_t text_base, uint32_t* out_line) {
  if (addr < text_base)
    return 0;
  return addr_to_line(((const WasmSession*)d)->prog_source, addr - text_base, out_line);
}

EXPORT int wasm_line_to_addr(const DebuggerState* d, uint32_t line, uint32_t text_base, uint32_t* out_addr) {
  uint32_t off;
  if (!line_to_addr(((const WasmSession*)d)->prog_source, line, &off))
    return 0;
  if (out_addr)
    *out_addr = text_base + off;
  return 1;
}

EXPORT uint32_t wasm_addr_for_line(const DebuggerState* d, uint32_t line, uint32_t text_base) {
  uint32_t addr = 0;
  return wasm_line_to_addr(d, line, text_base, &addr) ? addr : 0;
}

EXPORT uint32_t wasm_line_for_addr(const DebuggerState* d, uint32_t addr, uint32_t text_base) {
  uint32_t line = 0;
  return wasm_addr_to_line(d, addr, text_base, &line) ? line : 0;
}

EXPORT int wasm_bp_add_line(DebuggerState* d, uint32_t line, uint32_t text_base) {
  uint32_t addr;
  if (!wasm_line_to_addr(d, line, text_base, &addr))
    return 0;
  return debugger_add_breakpoint(d, addr);
}

EXPORT void wasm_snapshot(const DebuggerState* d, uint32_t* out) {
  out[0] = d->prog->pc;
  memcpy(&out[1], d->prog->registers, sizeof d->prog->registers);
  out[33] = d->prog->status;
  out[34] = (uint32_t)d->prog->exit_code;
  out[35] = d->last_step.status;
  out[36] = d->last_step.pc_old;
  out[37] = d->last_step.raw;
}

EXPORT int wasm_sym_lookup(SymbolTable* t, const char* name, size_t len, uint32_t* out_value) {
  Symbol s;
  if (!resolve_symbol(t, name, len, &s))
    return 0;
  if (out_value)
    *out_value = s.value;
  return 1;
}

EXPORT uint32_t wasm_symbol_value(const DebuggerState* d, const char* name, size_t len) {
  Symbol s;
  if (!d || !d->symbol_table || !name || !resolve_symbol(d->symbol_table, name, len, &s))
    return UINT32_MAX;
  return s.value;
}

EXPORT char* wasm_sym_name_for_value(SymbolTable* t, uint32_t val, int type) {
  const Symbol* s = value_to_symbol(t, val, (SymbolType)type);
  return s ? dup_n(s->name, s->len) : NULL;
}

EXPORT const Symbol* wasm_sym_first(const SymbolTable* t) { return t->head; }
EXPORT const Symbol* wasm_sym_next(const Symbol* s) { return s->next; }
EXPORT char* wasm_sym_name(const Symbol* s) { return dup_n(s->name, s->len); }
EXPORT uint32_t wasm_sym_value(const Symbol* s) { return s->value; }
EXPORT uint32_t wasm_sym_line(const Symbol* s) { return s->line; }
EXPORT int wasm_sym_type(const Symbol* s) { return s->type; }
EXPORT int wasm_sym_section(const Symbol* s) { return s->section; }

#endif