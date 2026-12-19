#ifndef COINPULSE_PATHS_H
#define COINPULSE_PATHS_H

/*
 * Persistent transaction data shared by koin, paymentd and statusd.
 * /etc is backed by the OpenWrt writable overlay; do not put volatile
 * transaction records under /tmp.
 */
#define COINPULSE_DATA_DIR "/etc/coinpulse/data"

#ifndef EVENT_FILE
#define EVENT_FILE COINPULSE_DATA_DIR "/coin-events.log"
#endif
#ifndef PENDING_FILE
#define PENDING_FILE COINPULSE_DATA_DIR "/coin-events.pending"
#endif
#ifndef BAD_FILE
#define BAD_FILE COINPULSE_DATA_DIR "/coin-events.bad"
#endif
#ifndef LOCK_FILE
#define LOCK_FILE COINPULSE_DATA_DIR "/coin-events.lock"
#endif
#ifndef SEQ_FILE
#define SEQ_FILE COINPULSE_DATA_DIR "/coin-event-seq"
#endif
#ifndef STATE_FILE
#define STATE_FILE COINPULSE_DATA_DIR "/payment-session.json"
#endif
#ifndef STATE_LOCK_FILE
#define STATE_LOCK_FILE COINPULSE_DATA_DIR "/payment-state.lock"
#endif

#endif
