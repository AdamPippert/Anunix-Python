/*
 * main.c — GDPy interpreter entry point.
 *
 * Usage:
 *   gdpy <file.py>        execute a Python source file
 *   gdpy -c 'code'        execute a one-liner
 *   gdpy                  start the interactive REPL
 *
 * The interpreter runs a bytecode eval loop over a Python subset (not
 * full CPython 3.12 compatibility — see include/gdpy/common.h):
 *   1. Compile source to GDPy bytecode (frontend/compiler.c)
 *   2. Create a VM and main frame (runtime/vm.c)
 *   3. Execute with the gradient-descent eval loop (runtime/gradient.c)
 *   4. On unhandled exception, print a minimal traceback and exit 1
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "gdpy/common.h"
#include "gdpy/object.h"
#include "gdpy/bytecode.h"
#include "gdpy/vm.h"
#include "gdpy/gradient.h"
#include "gdpy/compiler.h"

/* ---------- file reading ------------------------------------------------ */

static char *read_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long sz = ftell(f);
	if (sz < 0) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	char *buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	buf[n] = '\0';
	return buf;
}

/* ---------- exception printing ----------------------------------------- */

static void print_exception(struct gdpy_vm *vm)
{
	if (!vm->exc.active)
		return;

	const char *type = "Exception";
	const char *msg  = "";

	if (vm->exc.type && vm->exc.type->type == GDPY_T_STR)
		type = vm->exc.type->v.s.data;
	if (vm->exc.value && vm->exc.value->type == GDPY_T_STR)
		msg  = vm->exc.value->v.s.data;

	if (msg && *msg)
		fprintf(stderr, "%s: %s\n", type, msg);
	else
		fprintf(stderr, "%s\n", type);
}

/* ---------- execute source string --------------------------------------- */

static int run_source(const char *src, const char *filename)
{
	struct gdpy_code *code = gdpy_compile_src(src, strlen(src), filename);
	if (!code) {
		fprintf(stderr, "gdpy: SyntaxError in %s\n", filename);
		return 1;
	}

	struct gdpy_vm *vm = gdpy_vm_create();
	if (!vm) {
		fprintf(stderr, "gdpy: out of memory creating VM\n");
		return 1;
	}

	struct gdpy_frame *frame = gdpy_frame_new(vm, code, vm->main_module, NULL);
	if (!frame) {
		gdpy_vm_destroy(vm);
		fprintf(stderr, "gdpy: out of memory creating frame\n");
		return 1;
	}

	if (getenv("GDPY_DISASM")) gdpy_disassemble(code);
	struct gdpy_obj *result = gdpy_eval(vm, frame);
	int rc = 0;

	if (!result && gdpy_vm_has_exc(vm)) {
		print_exception(vm);
		rc = 1;
	}

	GDPY_DECREF(result);
	gdpy_vm_destroy(vm);
	return rc;
}

/* ---------- interactive REPL ------------------------------------------- */

static int run_repl(void)
{
	fprintf(stdout,
		"GDPy %s (gradient-descent Python)\n"
		"Targets: x86_64, AArch64, RISC-V, Heteris-ISA\n"
		"Type 'exit()' or Ctrl-D to quit.\n",
		GDPY_VERSION_STR);

	struct gdpy_vm *vm = gdpy_vm_create();
	if (!vm) {
		fprintf(stderr, "gdpy: out of memory\n");
		return 1;
	}

	char line[4096];
	for (;;) {
		fprintf(stdout, ">>> ");
		fflush(stdout);

		if (!fgets(line, sizeof(line), stdin))
			break;

		size_t len = strlen(line);
		if (len > 0 && line[len - 1] == '\n')
			line[len - 1] = '\0';

		if (strcmp(line, "exit()") == 0 ||
		    strcmp(line, "quit()") == 0)
			break;

		if (line[0] == '\0')
			continue;

		struct gdpy_code *code = gdpy_compile_src(line, strlen(line), "<stdin>");
		if (!code) {
			fprintf(stderr, "  SyntaxError\n");
			continue;
		}

		struct gdpy_frame *frame = gdpy_frame_new(vm, code,
							  vm->main_module, NULL);
		if (!frame) {
			fprintf(stderr, "  MemoryError\n");
			continue;
		}

		struct gdpy_obj *result = gdpy_eval(vm, frame);

		if (!result && gdpy_vm_has_exc(vm)) {
			print_exception(vm);
			gdpy_vm_clear_exc(vm);
		} else if (result && result != GDPY_NONE) {
			/* Print non-None results (like CPython REPL). */
			struct gdpy_obj *s = gdpy_obj_repr(result);
			if (s && s->type == GDPY_T_STR)
				fprintf(stdout, "%s\n", s->v.s.data);
			GDPY_DECREF(s);
		}
		GDPY_DECREF(result);
	}

	fprintf(stdout, "\n");
	gdpy_vm_destroy(vm);
	return 0;
}

/* ---------- main -------------------------------------------------------- */

int main(int argc, char *argv[])
{
	if (argc == 1)
		return run_repl();

	if (argc == 3 && strcmp(argv[1], "-c") == 0)
		return run_source(argv[2], "<string>");

	if (argc >= 2 && argv[1][0] != '-') {
		char *src = read_file(argv[1]);
		if (!src) {
			fprintf(stderr, "gdpy: %s: %s\n",
				argv[1], strerror(errno));
			return 1;
		}
		int rc = run_source(src, argv[1]);
		free(src);
		return rc;
	}

	fprintf(stderr,
		"Usage: gdpy [file.py]\n"
		"       gdpy -c 'code'\n"
		"       gdpy          (interactive)\n");
	return 1;
}
