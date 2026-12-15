#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/sys_heap.h>

/* Root of the `atom` shell command; C++ files add subcommands to it. */
SHELL_SUBCMD_SET_CREATE(atom_cmds, (atom));
SHELL_CMD_REGISTER(atom, &atom_cmds, "Atom device commands", NULL);

int malloc_runtime_stats_get(struct sys_memory_stats *stats);

static void print_stack(const struct k_thread *thread, void *user_data)
{
	const struct shell *sh = user_data;
	size_t unused = 0;

	if (k_thread_stack_space_get(thread, &unused) == 0) {
		shell_print(sh, "  %-24s %4zu of %4zu B stack used", k_thread_name_get((k_tid_t)thread),
			    thread->stack_info.size - unused, thread->stack_info.size);
	}
}

static int cmd_mem(const struct shell *sh, size_t argc, char **argv)
{
	struct sys_memory_stats stats;

	if (malloc_runtime_stats_get(&stats) == 0) {
		shell_print(sh, "heap: %zu used, %zu peak, %zu free", stats.allocated_bytes,
			    stats.max_allocated_bytes, stats.free_bytes);
	}
	k_thread_foreach_unlocked(print_stack, (void *)sh);
	return 0;
}

SHELL_SUBCMD_ADD((atom), mem, NULL, "Show heap and stack use", cmd_mem, 1,
		 0);
