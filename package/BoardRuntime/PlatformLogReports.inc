// Cached counters from already selected board adapters; no fresh hardware accesses.
extern volatile uint32_t native_ufs_blocks_published,native_ufs_integrity_failures,native_ram_block_ready;
extern volatile uint64_t native_ufs_block_reads,native_ufs_block_failures,native_ufs_verified_blocks;
extern volatile uint64_t native_ufs_direct_reads,native_ufs_staged_reads;
extern volatile uint64_t native_ufs_read_ticks,native_ufs_verify_ticks;
extern volatile uint64_t native_ufs_copy_ticks,native_ufs_total_ticks;
extern volatile uint64_t native_ram_block_bytes,native_ram_block_reads,native_ram_block_writes,native_ram_block_failures,native_ram_block_resident_bytes;
extern volatile uint64_t p11_pmgr_reads,p11_pmgr_writes;
extern volatile int native_ram_block_activation_status,native_owner_cache_stage,native_owner_cache_status,native_owner_cache_mount_status,native_owner_cache_authorized,native_owner_cache_readonly,native_owner_data_status;
extern volatile uint64_t cb_keys[13];
extern volatile unsigned native_hid_stage,native_hid_input_events[8];
extern volatile int native_hid_load_status,native_hid_input_results[8];
extern char p17_media_text[3072];
extern char cheeseburger_cpufreq_row[160];
extern void cheeseburger_cpufreq_poll(void);
extern char cheeseburger_wifi_row[160];
extern char cheeseburger_wifi_diag[224];
extern char cheeseburger_wifi_qrtr[224];
extern char native_wifi_text[512][112] __attribute__((weak_import));
extern volatile uint32_t native_wifi_text_n __attribute__((weak_import));
extern char native_wifi_note[128][112] __attribute__((weak_import));
extern volatile uint32_t native_wifi_note_n __attribute__((weak_import));
extern unsigned sheng_wifi_rx_rows(char [][120], unsigned) __attribute__((weak_import));
extern unsigned int vm_page_free_count,vm_page_wire_count,vm_page_active_count,vm_page_inactive_count;
extern uint64_t max_mem;
static size_t platform_reports(char *out,size_t at,size_t cap){
 char row[256];at=put(out,at,cap,"[platform-storage-root-data-input]",40);
 cheeseburger_cpufreq_poll();
 if(cheeseburger_cpufreq_row[0])at=put(out,at,cap,cheeseburger_cpufreq_row,sizeof cheeseburger_cpufreq_row);
 if(cheeseburger_wifi_row[0])at=put(out,at,cap,cheeseburger_wifi_row,sizeof cheeseburger_wifi_row);
 if(cheeseburger_wifi_diag[0])at=put(out,at,cap,cheeseburger_wifi_diag,sizeof cheeseburger_wifi_diag);
 if(cheeseburger_wifi_qrtr[0])at=put(out,at,cap,cheeseburger_wifi_qrtr,sizeof cheeseburger_wifi_qrtr);
 if(&native_wifi_text_n && &native_wifi_text[0][0]){
  static uint32_t wifi_shown;
  uint32_t total=__atomic_load_n(&native_wifi_text_n,__ATOMIC_ACQUIRE);
  if(total>wifi_shown){
   if(total-wifi_shown>512u)wifi_shown=total-512u;
   at=put(out,at,cap,"[wifi-log]",16);
   for(unsigned n=0;wifi_shown<total && n<48u;++wifi_shown,++n)
    at=put(out,at,cap,native_wifi_text[wifi_shown&511u],112);
  }
 }
 if(&native_wifi_note_n && &native_wifi_note[0][0]){
  static uint32_t wifi_noted;
  uint32_t total=__atomic_load_n(&native_wifi_note_n,__ATOMIC_ACQUIRE);
  if(total>wifi_noted){
   if(total-wifi_noted>128u)wifi_noted=total-128u;
   at=put(out,at,cap,"[wifi-msg]",16);
   for(unsigned n=0;wifi_noted<total && n<24u;++wifi_noted,++n)
    at=put(out,at,cap,native_wifi_note[wifi_noted&127u],112);
  }
 }
 if(&sheng_wifi_rx_rows){
  char rxrows[4][120];
  unsigned rxn=sheng_wifi_rx_rows(rxrows,4);
  if(rxn){
   at=put(out,at,cap,"[wifi-rx]",16);
   for(unsigned i=0;i<rxn;++i)at=put(out,at,cap,rxrows[i],120);
  }
 }
 snprintf(row,sizeof row,"VM managed=%lluMiB free=%u wired=%u active=%u inactive=%u (4KiB pages)",max_mem>>20,vm_page_free_count,vm_page_wire_count,vm_page_active_count,vm_page_inactive_count);at=put(out,at,cap,row,sizeof row);
 snprintf(row,sizeof row,"UFS published=%u reads=%llu failures=%llu verified_blocks=%llu integrity_failures=%u direct=%llu staged=%llu rt_ms=%llu vt_ms=%llu ct_ms=%llu tt_ms=%llu",native_ufs_blocks_published,native_ufs_block_reads,native_ufs_block_failures,native_ufs_verified_blocks,native_ufs_integrity_failures,native_ufs_direct_reads,native_ufs_staged_reads,(unsigned long long)(native_ufs_read_ticks/19200ULL),(unsigned long long)(native_ufs_verify_ticks/19200ULL),(unsigned long long)(native_ufs_copy_ticks/19200ULL),(unsigned long long)(native_ufs_total_ticks/19200ULL));at=put(out,at,cap,row,sizeof row);
 snprintf(row,sizeof row,"RAM ready=%u bytes=%llu resident=%llu reads=%llu writes=%llu failures=%llu activation=%d Data_status=%d",native_ram_block_ready,native_ram_block_bytes,native_ram_block_resident_bytes,native_ram_block_reads,native_ram_block_writes,native_ram_block_failures,native_ram_block_activation_status,native_owner_data_status);at=put(out,at,cap,row,sizeof row);
 snprintf(row,sizeof row,"ROOT stage=%d status=%d mount=%d auth=%d ro=%d PMGR cached_reads=%llu cached_writes=%llu",native_owner_cache_stage,native_owner_cache_status,native_owner_cache_mount_status,native_owner_cache_authorized,native_owner_cache_readonly,p11_pmgr_reads,p11_pmgr_writes);at=put(out,at,cap,row,sizeof row);
 snprintf(row,sizeof row,"HID stage=%u load=%x reports=%u rc=%x KEY stage=%llu reads=%llu errors=%llu raw=%llx edges=%llu delivered=%llu",native_hid_stage,native_hid_load_status,native_hid_input_events[4],native_hid_input_results[4],cb_keys[0],cb_keys[2],cb_keys[3],cb_keys[4],cb_keys[6],cb_keys[7]);at=put(out,at,cap,row,sizeof row);
 at=put_report(out,at,cap,p17_media_text,3072);return at;
}
