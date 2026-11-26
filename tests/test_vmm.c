#define _POSIX_C_SOURCE 200809L

#include "Frame_Alloc.h"
#include "mmu.h"
#include "vmm.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef void (*Test_Action)(void);

static void check(bool condition, const char *message) {
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", message);
		exit(EXIT_FAILURE);
	}
}

static void start_process(Process *process, asid_t asid) {
	process->asid = asid;
	process->root = vmm_create_process_table();
	check(vmm_switch_process(process), "process switch should succeed");
}

static void check_mmu_result(MMU_Result actual, MMU_Result expected,
		const char *message) {
	if (actual != expected) {
		fprintf(stderr, "FAIL: %s (got %s, expected %s)\n", message,
			mmu_result_string(actual), mmu_result_string(expected));
		exit(EXIT_FAILURE);
	}
}

static void run_case(const char *name, Test_Action test) {
	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "FAIL: could not start %s\n", name);
		exit(EXIT_FAILURE);
	}
	if (child == 0) {
		(void)freopen("/dev/null", "w", stdout);
		test();
		_exit(EXIT_SUCCESS);
	}

	int status = 0;
	if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
		WEXITSTATUS(status) != EXIT_SUCCESS) {
		fprintf(stderr, "FAIL: %s\n", name);
		exit(EXIT_FAILURE);
	}
	printf("PASS: %s\n", name);
}

static void test_frame_allocator(void) {
	physical_frame_allocator_init();
	int frames[max_frames];
	for (int i = 0; i < max_frames; i++) {
		frames[i] = physical_frame_alloc();
		check(frames[i] >= 0, "allocate every frame");
	}
	check(physical_frame_alloc() == -1, "report frame exhaustion");
	physical_free_frame(frames[12]);
	physical_free_frame(frames[12]); //a second free must not duplicate the slot
	check(physical_frame_alloc() == frames[12], "reuse the freed frame");
	check(physical_frame_alloc() == -1, "duplicate free must not add a frame");
}

static void test_fault_results_and_arguments(void) {
	char byte = 0;
	uint64_t physical_address;
	check_mmu_result(mmu_translate(0x400000, access_read, true, NULL),
		mmu_fault_invalid_argument, "translation requires an output address");
	check_mmu_result(mmu_read(0, NULL, 1, true), mmu_fault_invalid_argument,
		"non-empty read requires a buffer");
	check_mmu_result(mmu_write(UINT64_MAX, &byte, 2, true), mmu_fault_invalid_argument,
		"write range must not wrap around the address space");
	check_mmu_result(mmu_translate(0x400000, access_read, true, &physical_address),
		mmu_fault_unmapped, "translation without a selected process reports a fault");
}

static void test_process_isolation(void) {
	vmm_init();
	Process first;
	Process second;
	start_process(&first, 1);
	second.asid = 2;
	second.root = vmm_create_process_table();
	const uint64_t va = 0x400000;
	check(vmm_mmap(&first, va, true, false, true, false), "map first process");
	check(vmm_mmap(&second, va, true, false, true, false), "map second process");

	const char first_data[] = "first address space";
	const char second_data[] = "second address space";
	char buffer[sizeof(second_data)];
	check_mmu_result(mmu_write(va, first_data, sizeof(first_data), true),
		mmu_ok, "write first process data");
	check(vmm_switch_process(&second), "switch to second process");
	check_mmu_result(mmu_write(va, second_data, sizeof(second_data), true),
		mmu_ok, "write second process data");
	check(vmm_switch_process(&first), "switch to first process");
	check_mmu_result(mmu_read(va, buffer, sizeof(first_data), true),
		mmu_ok, "read first process data");
	check(memcmp(buffer, first_data, sizeof(first_data)) == 0, "process data stays isolated");
	check(vmm_switch_process(&second), "switch back to second process");
	check_mmu_result(mmu_read(va, buffer, sizeof(second_data), true),
		mmu_ok, "read second process data");
	check(memcmp(buffer, second_data, sizeof(second_data)) == 0, "second process data stays isolated");

	vmm_destroy_page_table(first.root, 4);
	vmm_destroy_page_table(second.root, 4);
	vmm_cleanup();
}

static void test_live_asid_uniqueness(void) {
	vmm_init();
	Process first = {.asid = 21, .root = vmm_create_process_table()};
	Process second = {.asid = 21, .root = vmm_create_process_table()};
	check(vmm_switch_process(&first), "register first process ASID");
	check(!vmm_switch_process(&second), "reject duplicate live ASID");
	vmm_destroy_page_table(first.root, 4);
	check(vmm_switch_process(&second), "allow ASID reuse after owner is destroyed");
	vmm_destroy_page_table(second.root, 4);
	vmm_cleanup();
}

static void test_global_mapping_rules(void) {
	vmm_init();
	Process owner;
	Process other;
	start_process(&owner, 22);
	other.asid = 23;
	other.root = vmm_create_process_table();
	const uint64_t global_va = 0x900000;
	const uint64_t conflict_va = 0xA00000;
	check(vmm_mmap(&owner, global_va, true, false, true, true),
		"create canonical global page");
	const char expected[] = "shared global backing";
	char actual[sizeof(expected)];
	check_mmu_result(mmu_write(global_va, expected, sizeof(expected), true), mmu_ok,
		"write canonical global contents");
	check(vmm_mmap(&other, conflict_va, true, false, true, false),
		"create process-local mapping before global conflict check");
	check(!vmm_mmap(&owner, conflict_va, true, false, true, true),
		"reject global mapping that conflicts with a local mapping");
	check(vmm_switch_process(&other), "switch to process without global leaf tables");
	check_mmu_result(mmu_read(global_va, actual, sizeof(actual), true), mmu_ok,
		"read canonical global mapping from another process");
	check(memcmp(actual, expected, sizeof(expected)) == 0,
		"global mapping shares the same backing bytes");
	check(!vmm_mmap(&other, global_va, true, false, true, false),
		"reject process-local replacement of a global VA");
	check(!vmm_mmap(&other, global_va, true, false, true, true),
		"reject a second owner for a global VA");
	check(vmm_switch_process(&owner), "switch to global mapping owner");
	check(vmm_munmap(&owner, global_va), "owner unmaps global page");
	check(vmm_switch_process(&other), "return to other process after global unmap");
	check_mmu_result(mmu_read(global_va, actual, sizeof(actual), true),
		mmu_fault_unmapped, "owner unmap revokes global mapping everywhere");
	vmm_destroy_page_table(owner.root, 4);
	vmm_destroy_page_table(other.root, 4);
	vmm_cleanup();
}

static void test_shared_memory_copy_on_write(void) {
	vmm_init();
	Process source;
	Process target;
	start_process(&source, 26);
	target.asid = 27;
	target.root = vmm_create_process_table();
	const uint64_t source_va = 0xC00000;
	const uint64_t target_va = 0x1C00000;
	check(vmm_mmap(&source, source_va, true, false, true, false),
		"map source page");
	const char original[] = "shared original";
	const char changed[] = "private changed";
	char actual[sizeof(original)];
	check_mmu_result(mmu_write(source_va, original, sizeof(original), true),
		mmu_ok, "initialize source page");
	check(vmm_mmap_shared(&source, source_va, &target, target_va),
		"map source page into target at another VA");
	check(vmm_switch_process(&target), "switch to shared mapping target");
	check_mmu_result(mmu_read(target_va, actual, sizeof(actual), true), mmu_ok,
		"read shared page from target");
	check(memcmp(actual, original, sizeof(original)) == 0,
		"target initially sees source bytes");
	uint64_t source_pa;
	uint64_t target_pa;
	check_mmu_result(mmu_translate(target_va, access_read, true, &target_pa),
		mmu_ok, "translate target shared page");
	check(vmm_switch_process(&source), "switch back to source mapping");
	check_mmu_result(mmu_translate(source_va, access_read, true, &source_pa),
		mmu_ok, "translate source shared page");
	check(source_pa == target_pa, "shared mappings refer to one physical frame");
	check(vmm_switch_process(&target), "switch to target for a private write");
	check(vmm_mprotect_range(&target, target_va, 1,
		false, false, true), "temporarily protect the shared page as read-only");
	check_mmu_result(mmu_write(target_va, changed, sizeof(changed), true),
		mmu_fault_write_permission, "write protection blocks a COW mapping");
	check(vmm_mprotect_range(&target, target_va, 1,
		true, false, true), "restore write access without bypassing COW");
	check_mmu_result(mmu_write(target_va, changed, sizeof(changed), true), mmu_ok,
		"write to shared page triggers copy-on-write");
	check_mmu_result(mmu_read(target_va, actual, sizeof(actual), true), mmu_ok,
		"read target private copy");
	check(memcmp(actual, changed, sizeof(changed)) == 0,
		"target sees its private modified bytes");
	check(vmm_switch_process(&source), "switch to original source");
	check_mmu_result(mmu_read(source_va, actual, sizeof(actual), true), mmu_ok,
		"read source after target copy-on-write");
	check(memcmp(actual, original, sizeof(original)) == 0,
		"target write leaves source bytes unchanged");
	check(vmm_get_stats().copy_on_write_faults == 1,
		"count the copy-on-write split");
	vmm_destroy_page_table(source.root, 4);
	vmm_destroy_page_table(target.root, 4);
	vmm_cleanup();
}

static void test_shared_page_swap(void) {
	vmm_init();
	Process source;
	Process target;
	start_process(&source, 28);
	target.asid = 29;
	target.root = vmm_create_process_table();
	const uint64_t base = 0x30000000;
	const uint64_t target_va = 0x40000000;
	const char original[] = "shared data survives swap";
	const char changed[] = "target owns new contents";
	char actual[sizeof(original)];
	check(vmm_mmap(&source, base, true, false, true, false),
		"map page to share before eviction");
	check_mmu_result(mmu_write(base, original, sizeof(original), true), mmu_ok,
		"write shared page before eviction");
	check(vmm_mmap_shared(&source, base, &target, target_va),
		"create shared backing before eviction");
	for (int i = 1; i <= max_frames; i++) {
		uint64_t va = base + (uint64_t)i * page_size;
		uint64_t physical_address;
		check(vmm_mmap(&source, va, true, false, true, false),
			"map page to force shared eviction");
		check_mmu_result(mmu_translate(va, access_read, true, &physical_address),
			mmu_ok, "touch page to force shared eviction");
	}
	check(vmm_switch_process(&target), "switch to target after source eviction");
	check_mmu_result(mmu_read(target_va, actual, sizeof(actual), true), mmu_ok,
		"page shared backing in through target mapping");
	check(memcmp(actual, original, sizeof(original)) == 0,
		"swap-in restores shared bytes for target");
	check_mmu_result(mmu_write(target_va, changed, sizeof(changed), true), mmu_ok,
		"copy-on-write a swapped shared page");
	check(vmm_switch_process(&source), "switch to source after target split");
	check_mmu_result(mmu_read(base, actual, sizeof(actual), true), mmu_ok,
		"read source after swapped copy-on-write");
	check(memcmp(actual, original, sizeof(original)) == 0,
		"copy-on-write after swap preserves the source page");
	VMM_Stats stats = vmm_get_stats();
	check(stats.swap_page_ins >= 1 && stats.copy_on_write_faults == 1,
		"count shared swap-in and copy-on-write");
	vmm_destroy_page_table(source.root, 4);
	vmm_destroy_page_table(target.root, 4);
	vmm_cleanup();
}

static void test_permissions(void) {
	vmm_init();
	Process process;
	start_process(&process, 3);
	const uint64_t va = 0x500000;
	check(vmm_mmap(&process, va, false, false, true, false),
		"map a read-only page");
	char byte;
	check_mmu_result(mmu_read(va, &byte, sizeof(byte), true), mmu_ok,
		"read from a read-only page");
	check_mmu_result(mmu_write(va, &byte, sizeof(byte), true), mmu_fault_write_permission,
		"write to a read-only page reports a fault");
	uint64_t physical_address;
	check_mmu_result(mmu_translate(va, access_exec, true, &physical_address),
		mmu_fault_execute_permission, "execute from a non-executable page reports a fault");

	check(vmm_mmap(&process, va, true, false, false, false),
		"remap page as kernel-only");
	check_mmu_result(mmu_read(va, &byte, sizeof(byte), true), mmu_fault_privilege,
		"user read from kernel page reports a fault");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
}

static void test_mapping_lifecycle(void) {
	vmm_init();
	Process process;
	start_process(&process, 4);
	const uint64_t va = 0x700000;
	check(vmm_mmap(&process, va, true, false, true, false), "create initial mapping");
	const char data[] = "old contents";
	check_mmu_result(mmu_write(va, data, sizeof(data), true), mmu_ok,
		"write before remapping");
	check(vmm_mmap(&process, va, false, false, true, false), "replace mapping permissions");
	char zeroed[sizeof(data)];
	check_mmu_result(mmu_read(va, zeroed, sizeof(zeroed), true), mmu_ok,
		"read remapped page");
	for (size_t i = 0; i < sizeof(zeroed); i++) {
		check(zeroed[i] == 0, "remapping starts with a fresh zero-filled page");
	}
	check_mmu_result(mmu_write(va, data, sizeof(data), true), mmu_fault_write_permission,
		"remapped read-only permissions must reach the TLB");
	check(vmm_munmap(&process, va), "unmap existing page");
	check(!vmm_munmap(&process, va), "unmapping twice reports no mapping");
	char byte;
	check_mmu_result(mmu_read(va, &byte, sizeof(byte), true), mmu_fault_unmapped,
		"access after unmap reports an unmapped fault");
	check(vmm_mmap(&process, va, true, false, true, false), "map again after unmap");
	check_mmu_result(mmu_write(va, data, sizeof(data), true), mmu_ok,
		"write after mapping again");
	check(vmm_munmap(&process, va), "unmap remapped page");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
}

static void test_range_mapping_and_protection(void) {
	vmm_init();
	Process process;
	start_process(&process, 30);
	const uint64_t base = 0x60000000;
	const size_t page_count = 3;
	check(vmm_mmap_range(&process, base, page_count,
		true, true, true, false), "map a range of pages");
	const char value[] = "range data";
	char result[sizeof(value)];
	for (size_t i = 0; i < page_count; i++) {
		uint64_t va = base + (uint64_t)i * page_size;
		check_mmu_result(mmu_write(va, value, sizeof(value), true), mmu_ok,
			"write to each range mapping");
	}

	check(vmm_mprotect_range(&process, base, page_count,
		false, true, true), "make the range read-only");
	check_mmu_result(mmu_write(base + page_size, value, sizeof(value), true),
		mmu_fault_write_permission, "protection change invalidates cached write permission");
	uint64_t physical_address;
	check_mmu_result(mmu_translate(base + page_size, access_exec, true,
		&physical_address), mmu_ok, "range protection enables executable access");

	check(vmm_mprotect_range(&process, base, page_count,
		true, false, false), "change permissions across the range");
	check_mmu_result(mmu_write(base, value, sizeof(value), true), mmu_fault_privilege,
		"range protection enforces kernel-only access");
	check_mmu_result(mmu_write(base, value, sizeof(value), false), mmu_ok,
		"kernel can write after protection change");
	check(vmm_munmap_range(&process, base, page_count), "unmap the full range");
	check_mmu_result(mmu_read(base, result, sizeof(result), true),
		mmu_fault_unmapped, "range unmap removes every page");

	// A conflict later in a map range must leave earlier free pages untouched.
	uint64_t occupied_va = base + 5 * page_size;
	check(vmm_mmap(&process, occupied_va, true, false, true, false),
		"map page to create a range conflict");
	check(!vmm_mmap_range(&process, occupied_va - page_size, 2,
		true, false, true, false), "reject a range containing an existing mapping");
	check_mmu_result(mmu_translate(occupied_va - page_size, access_read, true,
		&physical_address), mmu_fault_unmapped,
		"failed range map leaves earlier pages unmapped");
	check(!vmm_munmap_range(&process, occupied_va - page_size, 2),
		"reject a range unmap containing a missing page");
	check_mmu_result(mmu_translate(occupied_va, access_read, true,
		&physical_address), mmu_ok, "failed range unmap preserves existing pages");
	check(!vmm_mmap_range(&process, base, 0, true, false, true, false),
		"reject an empty range");
	check(!vmm_mmap_range(&process, base + 1, 1, true, false, true, false),
		"reject an unaligned range");
	uint64_t last_page = UINT64_MAX & ~((uint64_t)page_size - 1);
	check(!vmm_mmap_range(&process, last_page, 2, true, false, true, false),
		"reject a range that wraps the virtual address space");
	check(vmm_munmap(&process, occupied_va), "remove the remaining mapping");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
}

static void test_cross_page_bytes(void) {
	vmm_init();
	Process process;
	start_process(&process, 5);
	const uint64_t base = 0x800000;
	check(vmm_mmap(&process, base, true, false, true, false), "map first transfer page");
	check(vmm_mmap(&process, base + page_size, true, false, true, false), "map second transfer page");
	const char expected[] = "transfer spans two virtual pages";
	char actual[sizeof(expected)];
	uint64_t va = base + page_size - 4;
	check_mmu_result(mmu_write(va, expected, sizeof(expected), true), mmu_ok,
		"write across page boundary");
	check_mmu_result(mmu_read(va, actual, sizeof(actual), true), mmu_ok,
		"read across page boundary");
	check(memcmp(actual, expected, sizeof(expected)) == 0, "cross-page data matches");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
}

static void test_statistics_counters(void) {
	vmm_init();
	Process process;
	start_process(&process, 24);
	const uint64_t va = 0xB00000;
	check(vmm_mmap(&process, va, true, false, true, false),
		"map page for statistics test");
	char byte = 0;
	check_mmu_result(mmu_read(va, &byte, 1, true), mmu_ok,
		"first read faults in a zero-filled page");
	check_mmu_result(mmu_read(va, &byte, 1, true), mmu_ok,
		"second read hits the TLB");
	check_mmu_result(mmu_write(va, &byte, 1, true), mmu_ok,
		"write hits the TLB");
	check(vmm_munmap(&process, va), "unmap page for statistics test");

	VMM_Stats stats = vmm_get_stats();
	check(stats.process_switches == 1, "count process switches");
	check(stats.mappings == 1 && stats.unmaps == 1,
		"count successful map and unmap operations");
	check(stats.tlb_misses == 1 && stats.tlb_hits == 2,
		"count TLB hits and misses");
	check(stats.page_faults == 1 && stats.zero_fill_page_ins == 1 &&
		stats.swap_page_ins == 0, "count zero-fill page faults separately");
	check(stats.bytes_read == 2 && stats.bytes_written == 1,
		"count successfully transferred bytes");

	vmm_reset_stats();
	stats = vmm_get_stats();
	check(stats.process_switches == 0 && stats.mappings == 0 &&
		stats.tlb_hits == 0 && stats.page_faults == 0 &&
		stats.bytes_read == 0 && stats.bytes_written == 0,
		"reset clears accumulated statistics");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
}

static void test_clock_replacement(void) {
	vmm_init();
	check(vmm_get_replacement_policy() == vmm_replacement_fifo,
		"FIFO remains the default replacement policy");
	check(vmm_set_replacement_policy(vmm_replacement_clock),
		"enable Clock replacement");
	check(!vmm_set_replacement_policy((VMM_Replacement_Policy)99),
		"reject an unsupported replacement policy");

	Process process;
	start_process(&process, 25);
	const uint64_t base = 0x20000000;
	for (int i = 0; i <= max_frames; i++) {
		check(vmm_mmap(&process, base + (uint64_t)i * page_size,
			true, false, true, false), "map page for Clock test");
	}

	// Fill RAM and give the first two pages a second chance ahead of page 2.
	for (int i = 0; i < max_frames; i++) {
		uint64_t physical_address;
		check_mmu_result(mmu_translate(base + (uint64_t)i * page_size,
			access_read, true, &physical_address), mmu_ok,
			"touch page under Clock replacement");
	}
	uint16_t l4 = get_L4(base + 2 * page_size);
	uint16_t l3 = get_L3(base + 2 * page_size);
	uint16_t l2 = get_L2(base + 2 * page_size);
	uint16_t l1 = get_L1(base + 2 * page_size);
	Table_Node *l3_table = (Table_Node *)process.root->entries[l4].address;
	Table_Node *l2_table = (Table_Node *)l3_table->entries[l3].address;
	Table_Node *l1_table = (Table_Node *)l2_table->entries[l2].address;
	l1_table->entries[l1].accessed = false;

	uint64_t physical_address;
	check_mmu_result(mmu_translate(base + (uint64_t)max_frames * page_size,
		access_read, true, &physical_address), mmu_ok,
		"fault in one more page to trigger Clock");
	uint64_t faults_before_recheck = vmm_get_stats().page_faults;
	check_mmu_result(mmu_translate(base, access_read, true, &physical_address),
		mmu_ok, "first referenced page receives a second chance");
	check_mmu_result(mmu_translate(base + page_size, access_read, true,
		&physical_address), mmu_ok, "second referenced page stays resident");
	check(vmm_get_stats().page_faults == faults_before_recheck,
		"Clock evicts the unreferenced page instead of referenced pages");
	check_mmu_result(mmu_translate(base + 2 * page_size, access_read, true,
		&physical_address), mmu_ok, "page the unreferenced victim back in");
	VMM_Stats stats = vmm_get_stats();
	check(stats.page_faults == 130 && stats.zero_fill_page_ins == 129 &&
		stats.swap_page_ins == 1, "Clock pages the unreferenced victim back in");
	check(stats.clock_page_checks >= 3,
		"count Clock hand inspections");
	check(vmm_get_replacement_policy() == vmm_replacement_clock,
		"Clock remains selected until changed");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
}

static void test_swap_preserves_bytes(void) {
	vmm_init();
	Process process;
	start_process(&process, 6);
	const uint64_t base = 0x10000000;
	for (int i = 0; i <= max_frames; i++) {
		check(vmm_mmap(&process, base + (uint64_t)i * page_size,
			true, false, true, false), "map page for swap test");
	}

	const char expected[] = "saved across page eviction";
	char actual[sizeof(expected)];
	check_mmu_result(mmu_write(base, expected, sizeof(expected), true), mmu_ok,
		"write page before eviction");
	for (int i = 1; i <= max_frames; i++) {
		uint64_t physical_address;
		check_mmu_result(mmu_translate(base + (uint64_t)i * page_size,
			access_read, true, &physical_address), mmu_ok, "touch page for eviction");
	}
	check_mmu_result(mmu_read(base, actual, sizeof(actual), true), mmu_ok,
		"read evicted page back in");
	check(memcmp(actual, expected, sizeof(expected)) == 0, "swap preserves page bytes");
	uint64_t physical_address;
	check_mmu_result(mmu_translate(base + page_size, access_read, true,
		&physical_address), mmu_ok, "restore another swapped page");
	check(vmm_munmap(&process, base + 2 * page_size),
		"unmap a page that still owns a swap slot");
	uint64_t new_page = base + (uint64_t)(max_frames + 1) * page_size;
	check(vmm_mmap(&process, new_page, true, false, true, false),
		"map another page after freeing a swap slot");
	check_mmu_result(mmu_translate(new_page, access_read, true, &physical_address),
		mmu_ok, "evict another page using the freed slot");
	VMM_Stats stats = vmm_get_stats();
	check(stats.page_evictions > 0 &&
		stats.swap_page_outs == stats.page_evictions,
		"count successful page evictions and swap writes");
	check(stats.swap_page_ins > 0 &&
		stats.page_faults == stats.zero_fill_page_ins + stats.swap_page_ins,
		"count pages restored from swap");
	vmm_destroy_page_table(process.root, 4);
	vmm_cleanup();
	struct stat swap_file_info;
	check(stat("swap.bin", &swap_file_info) == 0, "read swap file size");
	check(swap_file_info.st_size == 2 * page_size,
		"restored swap slots are reused instead of extending the file");
}

int main(void) {
	run_case("frame allocator", test_frame_allocator);
	run_case("fault results and invalid arguments", test_fault_results_and_arguments);
	run_case("process isolation and switching", test_process_isolation);
	run_case("unique ASIDs for live processes", test_live_asid_uniqueness);
	run_case("consistent global mappings", test_global_mapping_rules);
	run_case("shared pages and copy-on-write isolation", test_shared_memory_copy_on_write);
	run_case("shared backing survives swap and copy-on-write", test_shared_page_swap);
	run_case("read, write, execute, and privilege permissions", test_permissions);
	run_case("remap, unmap, and map again", test_mapping_lifecycle);
	run_case("range mapping, unmapping, and protection", test_range_mapping_and_protection);
	run_case("byte access across page boundary", test_cross_page_bytes);
	run_case("statistics counters and reset", test_statistics_counters);
	run_case("Clock second-chance replacement", test_clock_replacement);
	run_case("swap preserves written bytes", test_swap_preserves_bytes);
	puts("All tests passed.");
	return EXIT_SUCCESS;
}
