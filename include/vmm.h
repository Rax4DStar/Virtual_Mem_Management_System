#ifndef VMM_H
#define VMM_H

#include "vmm_types.h"

typedef struct {
	uint64_t process_switches;
	uint64_t mappings;
	uint64_t unmaps;
	uint64_t tlb_hits;
	uint64_t tlb_misses;
	uint64_t page_faults;
	uint64_t zero_fill_page_ins;
	uint64_t swap_page_ins;
	uint64_t page_evictions;
	uint64_t swap_page_outs;
	uint64_t clock_page_checks;
	uint64_t copy_on_write_faults;
	uint64_t bytes_read;
	uint64_t bytes_written;
} VMM_Stats;

typedef enum {
	vmm_replacement_fifo = 0,
	vmm_replacement_clock = 1
} VMM_Replacement_Policy;

void vmm_init(void); 
void vmm_cleanup(void); 
// Return a snapshot of accumulated counters, or clear them for a new interval.
VMM_Stats vmm_get_stats(void);
void vmm_reset_stats(void);
// Select FIFO or Clock; new VMM instances start with FIFO selected. Clock
// keeps second-chance state in each page's accessed bit.
bool vmm_set_replacement_policy(VMM_Replacement_Policy policy);
VMM_Replacement_Policy vmm_get_replacement_policy(void);

Table_Node* vmm_create_process_table(void); //create root pagetable
// Select the root and ASID together; duplicate ASIDs or roots among live
// processes are rejected.
bool vmm_switch_process(Process *process);
// Map or replace a virtual page; a frame is allocated on first access. A
// global VA has one canonical owning mapping shared by every process.
bool vmm_mmap(Process *process, uint64_t va, bool writable, bool executable,
              bool user_mode, bool global_page);
// Map an aligned range of previously unmapped pages. The operation rolls back
// pages it created if a later mapping fails.
bool vmm_mmap_range(Process *process, uint64_t start_va, size_t page_count,
		bool writable, bool executable, bool user_mode, bool global_page);
// Map source_va into target_va using one backing page. Writable source pages
// become copy-on-write in both processes until either process writes. The
// source must be local, and target_va must not currently be mapped.
bool vmm_mmap_shared(Process *source, uint64_t source_va,
		Process *target, uint64_t target_va);
// Remove a mapping and release its resident frame, if it has one.
bool vmm_munmap(Process *process, uint64_t va);
// Unmap a range only when every page in it is mapped.
bool vmm_munmap_range(Process *process, uint64_t start_va, size_t page_count);
// Change write, execute, and user permissions on existing pages. COW mappings
// remain copy-on-write when write access is enabled.
bool vmm_mprotect_range(Process *process, uint64_t start_va, size_t page_count,
		bool writable, bool executable, bool user_mode);
// Copy bytes between a translated physical address and simulated memory.
bool vmm_read_physical(uint64_t address, void *buffer, size_t size);
bool vmm_write_physical(uint64_t address, const void *buffer, size_t size);
//forms a map VA-->mmap-->page tables-->page entry-->physical frame. 

void vmm_destroy_page_table(Table_Node *table, int level);
MMU_Result vmm_handle_page_fault(Page_Entry *pte, uint64_t va,
		Access_Type access, bool is_user, uint64_t *frame_base);
// Resolve a write to a copy-on-write shared mapping.
MMU_Result vmm_resolve_copy_on_write(Page_Entry *pte, Access_Type access,
		bool is_user);
// Resolve a globally mapped VPN to its canonical page entry.
Page_Entry *vmm_find_global_page(uint64_t vpn);

#endif
