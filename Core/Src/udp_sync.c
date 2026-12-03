/**
 * @file udp_sync.c
 * @brief The clock plane: time base, clock source, time-server election, NTP client and server.
 *
 * Everything time lives here; no other module reads the timer counter for wall time.
 *
 *   raw time        TIM2, free-running at 1 MHz, extended to 64 bit
 *   corrected time  raw time + offset: the clock all nodes share
 *
 * A node takes its time, in this order, from
 *   1. a node that claims to be the time server in its announces (a board that is not in
 *      the node list does); among several the lowest in the election order;
 *   2. the lowest member that serves time without the claim (the fallback), while it declares
 *      that its clock does not follow the given time server: the fleet stays on one time;
 *   3. the given time server (BERPS_IP_SYNC_HOST), while it answers;
 *   4. the fallback;
 * and from its own timer, if the first that applies is the node itself, or if there is
 * nobody to ask.
 *
 *   CLOCK SOURCE   where the offset comes from
 *
 *     state          event                                                     next    made by
 *     any            a burst is answered by the given time server              GIVEN   sync worker
 *     any            a burst is answered by a member's time server             MEMBER  sync worker
 *     any            the step of a change of the fleet's time is added         GIVEN   cycle task
 *     GIVEN          a request to the given server, while it is home, that     LOST    sync worker
 *                    could not be sent
 *     GIVEN, MEMBER  the given server is away and this node is elected         SELF    cycle task
 *     NEVER, LOST    the given server is away and no member serves             SELF    cycle task
 *
 *     NEVER   no clock yet: the node is silent.
 *     GIVEN   the offset comes from the given time server.
 *     MEMBER  the offset comes from a member's time server.
 *     SELF    the node's own timer is the clock, with the offset it had.
 *     LOST    a server clock that was given up: the node does not send.
 *
 *     The two writers never disagree for longer than a cycle: each write is a single store,
 *     and the cycle task repeats the election every cycle.
 *
 *   THE GIVEN TIME SERVER   whom an attempt asks
 *
 *        HOME --BERPS_SELF_CLOCK_FAILS failed attempts in a row--> AWAY
 *        HOME --the node that claimed to be the time server is gone--> AWAY
 *        HOME --this node takes the lead of a fleet that runs on a member's clock--> AWAY
 *        HOME --this node leads, and the given server's time has stepped--> AWAY
 *        AWAY --the step of a change of the fleet's time is added--> HOME
 *        AWAY --a burst is answered, on a node that does not lead--> HOME
 *
 *     HOME: attempts go to the given server, unless the leader comes before it (see above).
 *     AWAY: they go to the elected member, and the given server is asked again once per retry
 *     period (BERPS_TIME_SERVER_RETRY_S, counted on the shared clock; the cycle job asks for
 *     it): by the node that leads the time, and by a node whose leader follows the given
 *     server. Every other node leaves the given server to its leader.
 *     Beside it the worker counts consecutive failed attempts at the server it asks. From the
 *     first failure on it is in probe mode: single exchanges instead of full bursts, until one
 *     is answered. A node whose server falls silent keeps its last offset ("holdover"). A
 *     member's server that fails BERPS_SELF_CLOCK_FAILS attempts in a row is passed over by
 *     this node's election until it answers a probe again (one probe per retry period).
 *
 *   THE ELECTION (cycle task, every cycle)   who serves time, and whom this node asks
 *
 *     A node serves time if it claims to be the time server, or if it is one of the
 *     BERPS_TIME_SERVER_COUNT lowest members in the election order (lowest priority first,
 *     then the smaller UID), and declares it in its announces. Every node remembers the
 *     servers it hears. The one that comes first is its leader: a claiming one before the
 *     others, then the lowest. A serving node that comes before all it hears leads itself.
 *     A claiming leader is asked whatever the given time server does, and so is a leader on
 *     a clock of its own; another leader only while the given time server is away.
 *
 *   THE CHANGE OF THE FLEET'S TIME   one step that all nodes add in the same job
 *
 *     The node that leads the time on its own clock does not follow the given server when
 *     that answers again. Once per retry period it measures how far the given server is
 *     away, and when two periods in a row give the same step it hands that step out. The
 *     fleet then moves to the given server's time as one, whatever the size of the step.
 *
 *       role     event                                                        next
 *       NONE     leader: two retries in a row agree (SYNC_LADDER_CALM_US)     LEADS
 *       NONE     a burst at the leader, whose flag is up, brings its step     FOLLOWS
 *       LEADS,   the node's first announce of the next epoch                  the flag is up
 *       FOLLOWS
 *       LEADS,   an epoch ends in which every member announced with the       NONE: the step is added,
 *       FOLLOWS  flag, this node included                                     the given server is home
 *       LEADS    the flags it had seen are down again                         NONE: the same, late
 *       FOLLOWS  the leader declares that it follows the given server         NONE: the same, late
 *       LEADS    the deadline epoch begins; another node leads                NONE: the step is dropped
 *       FOLLOWS  the leader's flag is down; a burst at it brings no step;     NONE: the step is dropped
 *                another node leads
 *
 *     The flag is BERPS_TIME_SERVER_CHANGE in the status of the announce. While its flag is
 *     up a node's time server hands the step out with every reply: leap indicator 1, and the
 *     step as a signed 64-bit count of microseconds in bytes 4 to 11 (root delay and root
 *     dispersion, zero otherwise). The time stamps stay those of the clock the node runs on,
 *     so a node keeps correcting its clock while it holds a step. A node whose leader shows
 *     the flag asks it in its next sync turn. Every node decides alone, from the announces
 *     it heard, that the epoch has come; all add the same number in the first job of the
 *     next epoch. A step of more than one sub-epoch moves the epochs a node has stored
 *     (the cycle job does that); the node stays a member.
 *
 *     The same change follows when the given server's time steps while everything runs
 *     (more than SYNC_LADDER_RESET_US). A node that sees it does not take the result and
 *     raises its flag; the node that leads then looks itself, and if it sees the step too it
 *     leaves the given server: it leads on the clock it has, all nodes ask it, and two
 *     retries later it hands the step out. If it sees none, the first node takes its next
 *     result alone.
 *
 *   SYNC LADDER (cycle task)     how often a burst is due
 *
 *        rung 0 (0.5 s) --5 calm results in a row (offset step < 250 us)--> rung 1 (1 s) --> ... --> rung 4 (8 s)
 *        any rung --offset step > 500 us, or a failed attempt--> rung 0
 *
 *     Rung 0 is "acquiring", every higher rung "steady".
 *
 *   SYNC WORKER (its own task)   idle -> pick whom to ask -> probe or burst -> publish -> idle
 *
 *   TIME SERVER (lwIP's thread)  answers NTP requests while this node serves.
 *
 * A burst's result becomes the clock at once for a node without a clock and for a step larger
 * than one sub-epoch (a leap: this node alone is on another time line, and joins again);
 * otherwise it is stored and the cycle job applies it, so the clock never steps inside a cycle.
 */
#include "udp_sync.h"
#include "berps_protocol.h"
#include "berps_announce_fifo.h"

#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/netif.h"
#include "lwip/etharp.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern TIM_HandleTypeDef htim2;
extern struct netif gnetif;

/* ------------------------------------------------------------------ configuration */

#define GIVEN_ARP_WAIT_MS 5U       /* wait for the ARP answer of the given time server */
/* A step larger than this is a leap: the node joins again. A smaller step keeps the schedule;
   above about two sub-epochs the nodes would miss announces of the epoch and plan apart. */
#define SYNC_LEAP_US ((int64_t)BERPS_SUBEPOCH_US)
#define SYNC_MAX_MISSES 3          /* missed full bursts in a row before the server clock is given up */
#define SYNC_RECV_TIMEOUT_US 50000 /* wait for one reply */

#define SYNC_LADDER_RUNG_US BERPS_EPOCH_US /* interval on rung 0; doubles per rung */
#define SYNC_LADDER_TOP_RUNG 4U            /* 0.5 s << 4 = 8 s */
#define SYNC_LADDER_CALM_US 250            /* |offset step| below: a calm result */
#define SYNC_LADDER_RESET_US 500           /* |offset step| above: back to rung 0 */
#define SYNC_LADDER_CALM_N 5               /* calm results needed to climb one rung */

#define SYNC_PROBE_FAILS 1 /* failed attempts after which the worker probes instead of bursting */

/* NTPv4 packet (RFC 5905): length and the offsets of the time stamps used */
#define NTP_PKT_LEN 48U
#define NTP_OFF_ORIGINATE 24U /* the server echoes the request's transmit stamp here */
#define NTP_OFF_RECEIVE 32U
#define NTP_OFF_TRANSMIT 40U
#define NTP_MODE_CLIENT 3U
#define NTP_MODE_SERVER 4U
/* A member's time server that hands out the step of a change says so with this leap indicator
   (NTP: "a step of the time is coming") and puts the step, a signed 64-bit count of
   microseconds, where root delay and root dispersion are: both are zero in its other replies. */
#define NTP_LEAP_STEP 1U
#define NTP_OFF_STEP 4U

#define NTP_STRATUM_OWN 10U /* what a member on its own clock reports, as any free-running clock does */

#define UDP_SYNC_GO_SIGNAL (1U << 0)

#define TIME_SERVER_SLOTS 4U /* servers remembered: the lowest ones heard */
#define TIME_SERVER_HOLD_US ((uint64_t)BERPS_TIME_SERVER_HOLD_EPOCHS * BERPS_EPOCH_US) /* a server not heard for this long is dead */
#define REQUEST_STAMPS 8U    /* requests on their way from the interrupt to the responder */

/* NTP counts from 1900, the node's clock from 1970. */
#define NTP_UNIX_OFFSET_US 2208988800000000ULL

/* ------------------------------------------------------------------ state */

/** Where the node's offset comes from. */
typedef enum
{
    CLOCK_NEVER = 0, /* no clock yet; the offset is zero */
    CLOCK_GIVEN,     /* the offset comes from the given time server */
    CLOCK_MEMBER,    /* the offset comes from a member's time server */
    CLOCK_SELF,      /* the node's own timer is the clock, with the offset it had */
    CLOCK_LOST,      /* a server clock that was given up; the old offset is still applied */
} clock_source_t;

/* a serving node declares its clock source as its time-server status */
_Static_assert((unsigned)CLOCK_GIVEN == BERPS_TIME_SERVER_GIVEN, "status values follow the source");
_Static_assert((unsigned)CLOCK_MEMBER == BERPS_TIME_SERVER_MEMBER, "status values follow the source");
_Static_assert((unsigned)CLOCK_SELF == BERPS_TIME_SERVER_OWN, "status values follow the source");

static volatile clock_source_t g_clock_source = CLOCK_NEVER;
static volatile bool g_any_frame_received = false;

/* the given time server, as the sync worker sees it */
static volatile bool g_given_away = false;            /* it failed BERPS_SELF_CLOCK_FAILS attempts in a row */
static volatile uint32_t g_given_retry_period = 0;    /* retry period in which it went away or was probed last */
static volatile bool g_given_probe_in_flight = false; /* the attempt in flight starts with that probe */

/* a member's time server that does not answer this node; 0 = none. The election passes it
   over until a probe is answered again: one probe per retry period. IPv4, network byte order. */
static volatile uint32_t g_silent_server = 0;
static volatile uint32_t g_silent_probe_period = 0; /* retry period in which it fell silent or was probed last */

/** Whom an attempt asks. */
typedef enum
{
    TARGET_NONE = 0, /* nobody: the given server is away and no other member serves */
    TARGET_GIVEN,    /* the given time server */
    TARGET_MEMBER,   /* the elected member's time server */
} target_kind_t;

typedef struct
{
    target_kind_t kind;
    uint32_t address; /* IPv4, network byte order */
} sync_target_t;

static sync_target_t g_last_target = {TARGET_NONE, 0U}; /* of the last attempt */
static bool g_target_answered = false;                  /* it has answered a burst since it became the target */
static volatile uint32_t g_fail_count = 0;              /* failed attempts in a row at that target (bursts and probes) */
static uint32_t g_unanswered_count = 0;                 /* of them: sent and left without a reply */
static uint32_t g_miss_count = 0;                       /* full bursts in a row without a single reply */
static volatile uint8_t g_upstream_stratum = 0;         /* stratum the server asked last reported */

/* the election: written by the cycle task */
typedef struct
{
    bool used;
    uint8_t uid[BERPS_UID_LEN];
    uint8_t priority;
    uint8_t status;        /* BERPS_TIME_SERVER_*, as last declared */
    uint32_t address;      /* IPv4, network byte order */
    uint64_t heard_raw_us; /* arrival of its last announce */
} time_server_t;

typedef enum
{
    LEADER_NONE = 0, /* no server heard, and this node does not serve */
    LEADER_SELF,     /* this node serves and is lower than every server it hears */
    LEADER_PEER,     /* the lowest server heard */
} leader_t;

static time_server_t g_servers[TIME_SERVER_SLOTS];
static volatile leader_t g_leader = LEADER_NONE;
static volatile uint32_t g_leader_address = 0;
static uint8_t g_leader_uid[BERPS_UID_LEN];
static volatile bool g_leader_claims = false; /* the leader claims to be the time server: it is asked before the given server */
static volatile bool g_leader_apart = false;  /* the leader's clock does not follow the given server: it is asked before it too */
static volatile bool g_leader_change = false; /* the leader's announces carry the change flag */
static uint32_t g_member_asked = 0;           /* address of the member this node asks, 0 = none; the cycle task's */
static bool g_claims = false;                 /* this node claims to be the time server: it is not in the node list */
static volatile uint8_t g_time_server_status = BERPS_TIME_SERVER_NONE; /* what its announces declare */
static uint8_t g_my_uid[BERPS_UID_LEN];
static uint8_t g_my_priority = 255U;
static uint8_t g_my_ip[4];

/* offset: corrected = raw + offset. The pending pair is a burst's result waiting for the cycle job. */
static int64_t g_time_offset_us = 0;
static int64_t g_time_offset_pending_us = 0;
static bool g_time_offset_is_pending = false;
static uint64_t g_time_offset_wait_epoch = 0; /* the pending offset is the first of another server: it waits for this epoch (0: no wait) */
static volatile bool g_leap_pending = false; /* a burst moved the clock by more than SYNC_LEAP_US; the cycle job has not dealt with it yet */

/* the change of the fleet's time: one step that all nodes add in the same job */
typedef enum
{
    CHANGE_NONE = 0, /* no step is held */
    CHANGE_LEADS,    /* this node leads the time and hands its step out */
    CHANGE_FOLLOWS,  /* this node holds the step its leader hands out */
} change_role_t;

#define CHANGE_NO_EPOCH UINT64_MAX

static volatile change_role_t g_change = CHANGE_NONE;
static int64_t g_change_step_us = 0;                    /* what every node adds to its clock */
static uint32_t g_change_from = 0;                      /* FOLLOWS: the server the step came from; IPv4, network byte order */
static uint64_t g_change_flag_epoch = CHANGE_NO_EPOCH;  /* first epoch whose announces carry the flag; CHANGE_NO_EPOCH: it is not up yet */
static uint64_t g_change_deadline_epoch = 0;            /* LEADS: the change is called off when this epoch begins */
static uint8_t g_change_members = 0;                    /* LEADS: member count when the flag went up */
static bool g_change_flags_seen = false;                /* LEADS: a member peer has been flagged since then */
static int64_t g_change_done_step_us = 0;               /* the step this node added last as a follower ... */
static uint32_t g_change_done_from = 0;                 /* ... and the server it came from, while that may still hand it out; 0 = none */
static volatile bool g_change_apply = false;            /* the cycle job adds the step in its next adopt step */
static bool g_change_apply_late = false;                /* ... and does so after the job in which the others added it */
static volatile uint32_t g_change_generation = 0;       /* steps added so far: a burst measured across one is dropped */
static uint64_t g_change_seen_raw_us = 0;               /* arrival of the last announce that carried the flag; 0 = none yet */
static volatile uint32_t g_changes_done = 0;            /* steps added */
static volatile uint32_t g_changes_dropped = 0;         /* steps dropped */

/* A step of the given time server's time, seen by a node that follows it (more than
   SYNC_LADDER_RESET_US): the node does not take it, it tells the node that leads. */
typedef enum
{
    NOTICE_NONE = 0, /* nothing seen */
    NOTICE_UP,       /* seen: the flag is up, the results that show it are not taken */
    NOTICE_PASSED,   /* the node that leads did not act on it: the next result is taken, whatever it shows */
} notice_t;

static volatile notice_t g_notice = NOTICE_NONE;
static uint64_t g_notice_epoch = 0; /* NOTICE_UP: it passes when this epoch begins; 0 = not set yet */

/* the node that leads the time on its own clock: what the given server's last answered retry measured */
static bool g_given_seen = false;
static int64_t g_given_seen_step_us = 0; /* the given server's time minus this node's */
static uint32_t g_given_seen_period = 0; /* the retry period of that answer */

/* sync ladder: written by the cycle task only */
static volatile uint32_t g_ladder_rung = 0;
static int g_ladder_calm_count = 0;
static int64_t g_ladder_last_off = 0;
static bool g_ladder_have_last_off = false;
static volatile uint64_t g_last_result_raw_us = 0; /* the due clock starts here */

/* sync worker */
static osThreadId g_sync_worker = NULL;
static volatile bool g_attempt_in_flight = false; /* requested and not yet published */
static volatile uint32_t g_sync_result_seq = 0;
static volatile udp_sync_status_t g_sync_last_status = UDP_SYNC_RECV_FAIL;
static int g_sync_sock = -1;
static struct sockaddr_in g_sync_server_addr; /* the server the attempt in flight asks */

/* time server: the responder and the arrival stamps of the requests on their way to it */
typedef struct
{
    uint32_t client;     /* IPv4 source address of the request, network byte order */
    uint64_t t1;         /* its transmit field: with the address it names the request */
    uint64_t arrival_us; /* raw arrival time from the interrupt; 0 = entry free */
} request_stamp_t;

static struct udp_pcb *g_server_pcb = NULL;
static request_stamp_t g_request_stamps[REQUEST_STAMPS];
static uint32_t g_request_stamp_next = 0;
static volatile uint32_t g_requests_served = 0;
static volatile uint32_t g_request_stamp_miss = 0;

/* reply stamp: armed by the worker per exchange, latched by the receive hook */
static volatile bool g_reply_awaited = false;
static volatile uint64_t g_reply_arrival_us = 0;
static volatile uint64_t g_reply_expected_t1 = 0;

/* diagnostics of the last burst, and counters */
static uint32_t g_sync_count = 0;
static volatile uint32_t g_hook_miss_count = 0;
static volatile uint32_t g_last_sync_duration_us = 0;
static volatile int32_t g_last_rtt_us = 0;
static volatile int32_t g_last_rtt_margin_us = 0;
static volatile int g_last_n = 0;
static volatile int32_t g_last_rtt5_us = 0;
static volatile int32_t g_last_doff_us = 0;

/* age of the interrupt's arrival stamp when the EthIf thread reads the frame */
#define UDP_SYNC_RXS_BINS 10U
typedef struct
{
    uint32_t n;
    uint32_t sum_us;
    uint32_t max_us;
    uint32_t bin[UDP_SYNC_RXS_BINS];
} udp_sync_rxs_t;
static const uint32_t k_rxs_edge_us[UDP_SYNC_RXS_BINS - 1U] = {
    8U, 16U, 32U, 64U, 128U, 256U, 512U, 1024U, 4096U};
static udp_sync_rxs_t g_rxs_all;
static udp_sync_rxs_t g_rxs_sync;
static volatile uint32_t g_rxs_isr = 0;
static volatile uint32_t g_rxs_fallback = 0;

/* ------------------------------------------------------------------ time base */

/**
 * @brief Raw local time in microseconds, monotonic, 64 bit.
 *
 * Extends the 32-bit counter by counting its wraps; must be called at least once per
 * wrap (71 minutes), which every task does many times a second.
 */
uint64_t udp_sync_get_raw_time_us(void)
{
    static uint32_t last_cnt = 0;
    static uint64_t high = 0;

    taskENTER_CRITICAL();
    uint32_t cnt = (uint32_t)__HAL_TIM_GET_COUNTER(&htim2);
    if (cnt < last_cnt)
    {
        high += (1ULL << 32);
    }
    last_cnt = cnt;
    uint64_t now = high | cnt;
    taskEXIT_CRITICAL();

    return now;
}

/** @brief Raw timer counter, low 32 bits. Lock-free; for short spans and compare values. */
uint32_t udp_sync_get_raw_time_lo32(void)
{
    return (uint32_t)__HAL_TIM_GET_COUNTER(&htim2);
}

/** @brief The offset in force: corrected time minus raw time, microseconds. */
int64_t udp_sync_get_offset_us(void)
{
    taskENTER_CRITICAL();
    int64_t off = g_time_offset_us;
    taskEXIT_CRITICAL();
    return off;
}

/** @brief The shared clock: raw time plus the offset in force, microseconds since 1970. */
uint64_t udp_sync_get_corrected_time_us(void)
{
    int64_t offset = udp_sync_get_offset_us();
    return (uint64_t)((int64_t)udp_sync_get_raw_time_us() + offset); /* the counter is read last */
}

/**
 * @brief Make a stored burst result the clock. Called by the cycle job.
 *
 * The first result of another server than before waits for the epoch after the one it was
 * measured in: all nodes that turned to that server in the same epoch then change over in
 * the same job, the first of that epoch. Such an offset also becomes what the sync ladder
 * compares the next result with: the step between two servers' time lines says nothing
 * about how calm the clock is.
 *
 * @param epoch scheduling epoch of the job.
 * @return true if the clock changed.
 */
bool udp_sync_apply_pending_offset(uint64_t epoch)
{
    bool applied = false;

    taskENTER_CRITICAL();
    if (g_time_offset_is_pending && (epoch >= g_time_offset_wait_epoch))
    {
        if (g_time_offset_wait_epoch != 0U)
        {
            g_ladder_last_off = g_time_offset_pending_us;
        }
        g_time_offset_us = g_time_offset_pending_us;
        g_time_offset_is_pending = false;
        g_time_offset_wait_epoch = 0U;
        applied = true;
    }
    taskEXIT_CRITICAL();
    return applied;
}

/** @brief The newest offset a burst produced, applied or still stored. For the log line. */
int64_t udp_sync_get_published_offset_us(void)
{
    taskENTER_CRITICAL();
    int64_t off = g_time_offset_is_pending ? g_time_offset_pending_us : g_time_offset_us;
    taskEXIT_CRITICAL();
    return off;
}

/* ------------------------------------------------------------------ clock source */

/** @brief Does the offset come from a time server, the given one or a member's? */
bool udp_sync_is_synced(void)
{
    clock_source_t source = g_clock_source;
    return (source == CLOCK_GIVEN) || (source == CLOCK_MEMBER);
}

/**
 * @brief Is this source a clock a node may send by: a server's, or its own timer?
 *
 * @param source the clock source.
 */
static inline bool clock_is_valid(clock_source_t source)
{
    return (source == CLOCK_GIVEN) || (source == CLOCK_MEMBER) || (source == CLOCK_SELF);
}

/** @brief Has the node a clock it may send by: a server's, or its own timer? */
bool udp_sync_has_clock(void)
{
    return clock_is_valid(g_clock_source);
}

/**
 * @brief Is the server asked last not answering? The worker then sends single probes instead
 *        of bursts.
 *
 * For a synced node this is holdover: it keeps running on its last offset.
 */
bool udp_sync_is_probing(void)
{
    return g_fail_count >= SYNC_PROBE_FAILS;
}

/** @brief Has any frame been received since boot? Proves the receive path. Never turns false. */
bool udp_sync_any_frame_received(void)
{
    return g_any_frame_received;
}

/**
 * @brief May the node take part in the protocol?
 *
 * True once the node has had a clock. Never turns false again.
 */
bool udp_sync_startup_done(void)
{
    return g_clock_source != CLOCK_NEVER;
}

/**
 * @brief Cycle job: has a burst moved the clock by more than one sub-epoch since the last call?
 *
 * @return true once per leap.
 */
bool udp_sync_take_leap(void)
{
    taskENTER_CRITICAL();
    bool leaped = g_leap_pending;
    g_leap_pending = false;
    taskEXIT_CRITICAL();
    return leaped;
}

/**
 * @brief Clock source transition: the server clock is no longer trusted.
 *
 * Taken after SYNC_MAX_MISSES missed full bursts in a row or when a request could not be
 * sent. Only a node with a server clock has something to lose.
 */
static void clock_on_server_given_up(void)
{
    g_sync_count = 0;
    g_miss_count = 0;
    taskENTER_CRITICAL();
    if ((g_clock_source == CLOCK_GIVEN) || (g_clock_source == CLOCK_MEMBER))
    {
        g_clock_source = CLOCK_LOST;
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Clock source transition, made by the election: the node's own timer is the clock.
 *
 * Only while the given time server is not asked: for the node that leads itself, and for a
 * node without a valid clock (none yet, or a server clock given up) that is alone. Called
 * inside the election's critical section.
 *
 * @param target whom the next attempt asks.
 * @param leader who leads.
 * @param alone  no server at all was heard for the hold time.
 */
static void clock_on_election(target_kind_t target, leader_t leader, bool alone)
{
    if (target == TARGET_GIVEN)
    {
        return;
    }
    if ((leader == LEADER_SELF) || (alone && !clock_is_valid(g_clock_source)))
    {
        g_clock_source = CLOCK_SELF;
    }
}

/**
 * @brief Clock source transition: a burst was answered.
 *
 * @param answered_by the kind of server that answered. Called inside a critical section.
 */
static void clock_on_burst_answered(target_kind_t answered_by)
{
    g_clock_source = (answered_by == TARGET_GIVEN) ? CLOCK_GIVEN : CLOCK_MEMBER;
}

/**
 * @brief Leave probe mode: the server has answered, the next attempts are full bursts.
 *
 * Probe mode is entered by sync_on_attempt_failed, once SYNC_PROBE_FAILS attempts in a row
 * have failed.
 */
static void probe_mode_leave(void)
{
    g_fail_count = 0;
    g_unanswered_count = 0;
}

/* ------------------------------------------------------------------ the given time server */

/** @brief Address of the given time server, network byte order. */
static uint32_t given_server_address(void)
{
    return inet_addr(BERPS_SYNC_SERVER_IP);
}

/**
 * @brief The rule of whom an attempt asks.
 *
 *   the leader is another node, and it claims, or its clock does not follow
 *   the given server, or the given server is away                          ->  that member
 *   else the given server is home and the leader does not claim            ->  the given server
 *   else                                                                   ->  nobody
 *
 * A leader on a clock of its own is asked also by a node the given server still answers:
 * the fleet stays on one time, and returns to the given server in one step (the change).
 *
 * @param leader        who leads.
 * @param leader_claims the leader claims to be the time server.
 * @param leader_apart  the leader's clock does not follow the given time server.
 * @param given_away    the given time server is away.
 */
static target_kind_t target_kind(leader_t leader, bool leader_claims, bool leader_apart, bool given_away)
{
    if ((leader == LEADER_PEER) && (leader_claims || leader_apart || given_away))
    {
        return TARGET_MEMBER;
    }
    if (!given_away && !leader_claims)
    {
        return TARGET_GIVEN;
    }
    return TARGET_NONE;
}

/** @brief The kind of server the next attempt asks, by the last election. */
static target_kind_t target_kind_now(void)
{
    taskENTER_CRITICAL();
    target_kind_t kind = target_kind(g_leader, g_leader_claims, g_leader_apart, g_given_away);
    taskEXIT_CRITICAL();
    return kind;
}

/**
 * @brief Does the node's clock come from the given time server while it would ask a member now?
 *
 * Then the fleet runs on that member's time, and the node's clock is not the fleet's: it
 * took the given server's time before it heard who leads. A node that is not a member yet
 * asks the member before it joins (the cycle job reaches for it, the epoch task waits).
 */
bool udp_sync_clock_is_foreign(void)
{
    return (g_clock_source == CLOCK_GIVEN) && (target_kind_now() == TARGET_MEMBER);
}

/**
 * @brief Is the given time server's hardware address known? If not, ask for it.
 *
 * A probe to an unresolved address would make the stack broadcast ARP requests for five
 * seconds; one request per retry is enough. The answer takes a fraction of a millisecond, so
 * the worker waits for it: the probe of this node then falls into the same epoch as the
 * probes of the nodes that knew the address.
 *
 * @return true if the address is in the ARP table.
 */
static bool given_server_resolved(void)
{
    ip4_addr_t ip;
    struct eth_addr *mac = NULL;
    const ip4_addr_t *found = NULL;

    ip4_addr_set_u32(&ip, given_server_address());
    LOCK_TCPIP_CORE();
    bool known = (etharp_find_addr(&gnetif, &ip, &mac, &found) >= 0);
    if (!known)
    {
        (void)etharp_request(&gnetif, &ip);
    }
    UNLOCK_TCPIP_CORE();
    if (!known)
    {
        osDelay(GIVEN_ARP_WAIT_MS);
        LOCK_TCPIP_CORE();
        known = (etharp_find_addr(&gnetif, &ip, &mac, &found) >= 0);
        UNLOCK_TCPIP_CORE();
    }
    return known;
}

/**
 * @brief The retry period the shared clock is in.
 *
 * Counted on the corrected clock, so all nodes of one time line change period together.
 */
static uint32_t given_retry_period_now(void)
{
    return (uint32_t)(udp_sync_get_corrected_time_us() /
                      ((uint64_t)BERPS_TIME_SERVER_RETRY_S * 1000000ULL));
}

/**
 * @brief Is the given time server away, not yet asked in this retry period, and this node's to ask?
 *
 * The next attempt then starts with that retry, whoever is asked otherwise. A node whose
 * leader runs on a clock of its own leaves the given server to that leader; so does every
 * node while it holds the step of a change.
 */
bool udp_sync_given_retry_due(void)
{
    if (g_claims || g_leader_claims)
    {
        return false; /* a claimed time server comes before the given one */
    }
    if ((g_change != CHANGE_NONE) || ((g_leader == LEADER_PEER) && g_leader_apart))
    {
        return false;
    }
    return g_given_away && (given_retry_period_now() != g_given_retry_period);
}

/**
 * @brief One more attempt (burst or probe) at a server failed.
 *
 * The count is also the probe mode: from SYNC_PROBE_FAILS failures on,
 * udp_sync_is_probing() is true and the worker probes. After BERPS_SELF_CLOCK_FAILS
 * attempts in a row that the server left unanswered, the given time server is away (its
 * first retry is due in the next retry period), and a member's server is passed over by the
 * election until it answers a probe again. A request that could not be sent says nothing
 * about the server and does not count for that.
 *
 * @param asked  the server the attempt asked.
 * @param status how the attempt failed.
 */
static void sync_on_attempt_failed(sync_target_t asked, udp_sync_status_t status)
{
    if (g_fail_count < UINT32_MAX)
    {
        g_fail_count++;
    }
    if (status == UDP_SYNC_RESET)
    {
        g_unanswered_count = BERPS_SELF_CLOCK_FAILS; /* it answers probes and no burst: given up at once */
    }
    else if (status == UDP_SYNC_RECV_FAIL)
    {
        g_unanswered_count++;
    }
    else
    {
        return; /* not sent: that says nothing about the server */
    }
    if (g_unanswered_count < BERPS_SELF_CLOCK_FAILS)
    {
        return;
    }
    if ((asked.kind == TARGET_GIVEN) && !g_given_away)
    {
        g_given_retry_period = given_retry_period_now();
        g_given_away = true;
    }
    else if (asked.kind == TARGET_MEMBER)
    {
        g_silent_probe_period = given_retry_period_now();
        g_silent_server = asked.address;
    }
}

/** @brief Is a member's server marked silent and not yet probed in this retry period? */
static bool silent_probe_due(void)
{
    return (g_silent_server != 0U) && (given_retry_period_now() != g_silent_probe_period);
}

/**
 * @brief Is a probe of the retry period due: of the given time server, or of a member's
 *        server that fell silent?
 *
 * The cycle job asks for it when a retry period begins.
 */
bool udp_sync_probe_due(void)
{
    return udp_sync_given_retry_due() || silent_probe_due();
}

/* ------------------------------------------------------------------ the election */

/** @brief Does this server claim to be the time server? */
static bool server_claims(const time_server_t *server)
{
    return (server->status & BERPS_TIME_SERVER_CLAIM) != 0U;
}

/**
 * @brief Does time server A come before time server B?
 *
 * A node that claims to be the time server comes before one that serves as the fallback.
 * Among the claiming ones, and among the others, the lower node in the election order.
 *
 * @param a one server.
 * @param b the other.
 */
static bool server_comes_first(const time_server_t *a, const time_server_t *b)
{
    if (server_claims(a) != server_claims(b))
    {
        return server_claims(a);
    }
    return berps_election_is_lower(a->priority, a->uid, b->priority, b->uid);
}

/**
 * @brief Does this node, as a time server, come before a server it hears?
 *
 * @param other the server heard.
 */
static bool self_comes_first(const time_server_t *other)
{
    time_server_t self = {.priority = g_my_priority,
                          .status = g_claims ? BERPS_TIME_SERVER_CLAIM : BERPS_TIME_SERVER_NONE};

    memcpy(self.uid, g_my_uid, BERPS_UID_LEN);
    return server_comes_first(&self, other);
}

/**
 * @brief Is this entry a server heard within the hold time?
 *
 * @param server     the entry.
 * @param now_raw_us raw time to judge by.
 */
static bool server_is_live(const time_server_t *server, uint64_t now_raw_us)
{
    return server->used && ((now_raw_us - server->heard_raw_us) < TIME_SERVER_HOLD_US);
}

/**
 * @brief Forget the servers not heard for the hold time; find the one that comes first.
 *
 * @param now_raw_us     raw time now.
 * @param[out] heard_any receives whether a live server is left, also one that does not answer.
 * @return the live server that comes first, a silent one left out; NULL if there is none.
 */
static const time_server_t *servers_first(uint64_t now_raw_us, bool *heard_any)
{
    const time_server_t *first = NULL;

    *heard_any = false;
    for (uint32_t i = 0; i < TIME_SERVER_SLOTS; i++)
    {
        time_server_t *e = &g_servers[i];
        if (!server_is_live(e, now_raw_us))
        {
            e->used = false;
            continue;
        }
        *heard_any = true;
        if ((e->address != g_silent_server) && ((first == NULL) || server_comes_first(e, first)))
        {
            first = e;
        }
    }
    return first;
}

/**
 * @brief Has the node listened for servers for the hold time, on a link that stayed up?
 *
 * @param now_raw_us raw time now.
 */
static bool listened_for_hold(uint64_t now_raw_us)
{
    static uint64_t s_listening_since = 0; /* raw time of the first election, or of the last one without a link */

    if ((s_listening_since == 0U) || !netif_is_link_up(&gnetif))
    {
        s_listening_since = now_raw_us; /* without a link nobody can be heard */
    }
    return (now_raw_us - s_listening_since) >= TIME_SERVER_HOLD_US;
}

/**
 * @brief The time-server status a node declares in its announces.
 *
 * Where its clock comes from, plus the claim. A clock that still carries the offset of a
 * given server that is away is the node's own clock.
 *
 * @param serving    the node serves time.
 * @param source     its clock source.
 * @param given_away the given time server is away.
 */
static uint8_t declared_status(bool serving, clock_source_t source, bool given_away)
{
    if (!serving || !clock_is_valid(source))
    {
        return BERPS_TIME_SERVER_NONE;
    }
    uint8_t from = ((source == CLOCK_GIVEN) && given_away) ? BERPS_TIME_SERVER_OWN : (uint8_t)source;
    return g_claims ? (uint8_t)(from | BERPS_TIME_SERVER_CLAIM) : from;
}

/**
 * @brief Is this the address of a node this one could ask?
 *
 * In the nodes' network, a host address, and not this node's own.
 *
 * @param address IPv4 address, network byte order.
 */
static bool address_is_askable(uint32_t address)
{
    uint8_t ip[4];

    memcpy(ip, &address, sizeof(ip));
    return (ip[0] == BERPS_IP_0) && (ip[1] == BERPS_IP_1) && (ip[2] == BERPS_IP_2) &&
           (ip[3] != 0U) && (ip[3] != 255U) && (ip[3] != g_my_ip[3]);
}

/**
 * @brief Cycle job: an announce of another node has arrived; note what it says about time.
 *
 * A node that declares a time server is entered or refreshed, one that declares none is
 * removed. The table keeps the servers that would be asked first: with a full table a
 * newcomer takes the place of the last of them if it comes before it. Called for every
 * well-formed announce, also for one of another time line. A server must have an address
 * of the nodes' network. The change flag of any node, serving or not, is noted with its
 * arrival: a node that wants to join waits while it sees one.
 *
 * @param uid          UID of the announcing node.
 * @param priority     its priority.
 * @param address      IPv4 source address of the announce, network byte order.
 * @param status       its time-server status (BERPS_TIME_SERVER_*).
 * @param heard_raw_us raw arrival time of the announce.
 */
void udp_sync_time_server_heard(const uint8_t uid[BERPS_UID_LEN], uint8_t priority,
                                uint32_t address, uint8_t status, uint64_t heard_raw_us)
{
    time_server_t *known = NULL;  /* the announcing node's entry */
    time_server_t *vacant = NULL; /* an unused or dead entry */
    time_server_t *last = NULL;   /* the live entry of another node that comes last */

    if ((status & BERPS_TIME_SERVER_CHANGE) != 0U)
    {
        taskENTER_CRITICAL();
        g_change_seen_raw_us = heard_raw_us;
        taskEXIT_CRITICAL();
    }

    for (uint32_t i = 0; i < TIME_SERVER_SLOTS; i++)
    {
        time_server_t *e = &g_servers[i];
        if (e->used && (memcmp(e->uid, uid, BERPS_UID_LEN) == 0))
        {
            known = e;
        }
        else if (!server_is_live(e, heard_raw_us))
        {
            vacant = e;
        }
        else if ((last == NULL) || server_comes_first(last, e))
        {
            last = e;
        }
    }

    if (((status & BERPS_TIME_SERVER_SOURCE) == BERPS_TIME_SERVER_NONE) || !address_is_askable(address))
    {
        if (known != NULL)
        {
            known->used = false; /* it serves no more, or is nobody this node could ask */
        }
        return;
    }

    time_server_t heard = {.used = true, .priority = priority, .status = status,
                           .address = address, .heard_raw_us = heard_raw_us};
    memcpy(heard.uid, uid, BERPS_UID_LEN);

    time_server_t *entry = (known != NULL) ? known : vacant;
    if ((entry == NULL) && (last != NULL) && server_comes_first(&heard, last))
    {
        entry = last; /* a full table keeps the servers that come first */
    }
    if (entry != NULL)
    {
        *entry = heard;
    }
}

/* ------------------------------------------------------------------ the change of the fleet's time */

/**
 * @brief Drop the step this node holds, if it holds one. Its flag comes down with the next announce.
 *
 * Called inside a critical section.
 */
static void change_drop(void)
{
    if (g_change != CHANGE_NONE)
    {
        g_change = CHANGE_NONE;
        g_change_flag_epoch = CHANGE_NO_EPOCH;
        g_changes_dropped++;
    }
    g_change_apply = false;
}

/**
 * @brief Sync worker, on the node that leads the time on its own clock: the given time server
 *        has answered the retry of this period.
 *
 * The offset it measured is not taken. When the answers of two retry periods in a row give
 * the same step (within SYNC_LADDER_CALM_US), the node hands the newer one out. A server
 * that is still setting its own clock, or one bad measurement, moves nobody.
 *
 * @param offset the burst's offset: the given server's time minus this node's raw time.
 */
static void change_on_given_measured(int64_t offset)
{
    uint32_t period = given_retry_period_now();

    taskENTER_CRITICAL();
    int64_t step = offset - g_time_offset_us;
    bool agrees = g_given_seen && ((period - g_given_seen_period) == 1U) &&
                  (llabs(step - g_given_seen_step_us) <= SYNC_LADDER_CALM_US);
    g_given_seen = true;
    g_given_seen_step_us = step;
    g_given_seen_period = period;
    if (agrees && (g_change == CHANGE_NONE) && (g_leader == LEADER_SELF))
    {
        g_change = CHANGE_LEADS;
        g_change_step_us = step;
        g_change_flag_epoch = CHANGE_NO_EPOCH;
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Sync worker: a burst at a member's time server was answered, with a step or without one.
 *
 * A step is taken from the leader while its announces carry the flag. A burst without a
 * step, answered by the server the held step came from, says that this server hands it out
 * no more: the step is dropped. If that server has added the step meanwhile, the offset of
 * the same burst contains it.
 *
 * A server that still hands out the step this node has added already is behind this node by
 * that step: it missed the job in which the others added it, and catches up. Its offset is
 * not taken until then.
 *
 * @param address  the server asked; IPv4, network byte order.
 * @param has_step its replies carried a step.
 * @param step     that step.
 * @return false if the offset of this burst must not be taken.
 */
static bool change_on_member_burst(uint32_t address, bool has_step, int64_t step)
{
    taskENTER_CRITICAL();
    if (address == g_change_done_from)
    {
        if (has_step && (step == g_change_done_step_us))
        {
            taskEXIT_CRITICAL();
            return false;
        }
        g_change_done_from = 0U; /* it has caught up, or hands out another step */
    }
    if (has_step)
    {
        bool from_leader = (g_leader == LEADER_PEER) && (g_leader_address == address);
        if ((g_change == CHANGE_NONE) && from_leader && g_leader_change)
        {
            g_change = CHANGE_FOLLOWS;
            g_change_step_us = step;
            g_change_from = address;
            g_change_flag_epoch = CHANGE_NO_EPOCH;
        }
        else if ((g_change == CHANGE_FOLLOWS) && (g_change_from == address) && (step != g_change_step_us))
        {
            g_change_step_us = step; /* another step than the one held: the flag starts anew */
            g_change_flag_epoch = CHANGE_NO_EPOCH;
            g_change_apply = false;
        }
    }
    else if ((g_change == CHANGE_FOLLOWS) && (g_change_from == address))
    {
        change_drop();
    }
    taskEXIT_CRITICAL();
    return true;
}

/**
 * @brief Cycle job, after every election: what the election means for a step this node holds.
 *
 *   LEADS    this node leads no more                                             drop the step
 *   FOLLOWS  another node leads than the one the step came from                  drop the step
 *   FOLLOWS  the leader declares that its clock follows the given server: it
 *            has added the step in a job this node missed                        add it too
 *   FOLLOWS  the leader's flag is down: it has called the change off             drop the step
 *
 * And for a step of the given server's time this node has noticed (g_notice): the notice
 * ends when the leader no longer follows the given server.
 */
static void change_on_election(void)
{
    taskENTER_CRITICAL();
    if ((g_leader != LEADER_PEER) || (g_leader_address != g_change_done_from))
    {
        g_change_done_from = 0U; /* another node leads than the one the added step came from */
    }
    if ((g_leader != LEADER_PEER) || g_leader_apart || g_leader_claims)
    {
        g_notice = NOTICE_NONE; /* the node that leads has left the given server: the step is in its hands */
    }
    if (g_change == CHANGE_LEADS)
    {
        if ((g_leader != LEADER_SELF) || g_claims)
        {
            change_drop();
        }
    }
    else if (g_change == CHANGE_FOLLOWS)
    {
        if ((g_leader != LEADER_PEER) || (g_leader_address != g_change_from))
        {
            change_drop();
        }
        else if (!g_leader_apart)
        {
            g_change_apply = true;
            g_change_apply_late = true;
        }
        else if (!g_leader_change)
        {
            change_drop();
        }
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Epoch task, at every announce: the time-server status to send.
 *
 * The status the election set, plus the change flag while this node holds a step. The flag
 * goes up with the first announce of an epoch, so that all announces of an epoch say the
 * same and every node that hears one of them decides alike; it comes down at once. On the
 * node that leads, the flag's first epoch sets the deadline of the change: twice the time
 * a change takes when every member fetches the step in its own sync turn (one sub-epoch
 * per member, then one epoch with all flags up).
 *
 * The flag is also up, at once, while this node has noticed a step of the given server's
 * time and waits for the node that leads to look (g_notice).
 *
 * @param epoch          scheduling epoch of the announce.
 * @param first_of_epoch it is this node's first announce of that epoch.
 * @param members        member count.
 * @return the status byte.
 */
uint8_t udp_sync_announce_status(uint64_t epoch, bool first_of_epoch, uint8_t members)
{
    taskENTER_CRITICAL();
    uint8_t status = g_time_server_status;
    if (g_change != CHANGE_NONE)
    {
        if (first_of_epoch && (g_change_flag_epoch == CHANGE_NO_EPOCH))
        {
            g_change_flag_epoch = epoch;
            g_change_deadline_epoch = epoch + 2U * (((uint64_t)members / BERPS_SUBEPOCH_COUNT) + 2U);
            g_change_members = members;
            g_change_flags_seen = false;
        }
        if (g_change_flag_epoch != CHANGE_NO_EPOCH)
        {
            status |= BERPS_TIME_SERVER_CHANGE;
        }
    }
    if (g_notice == NOTICE_UP)
    {
        status |= BERPS_TIME_SERVER_CHANGE;
    }
    taskEXIT_CRITICAL();
    return status;
}

/**
 * @brief Cycle job, first job of an epoch: is the change complete, or called off?
 *
 * Complete: in the epoch that ended every member announced with the flag, this node
 * included. Every node hears the same announces, so all decide alike, in the same job. A
 * node that hears no member decides nothing, unless it leads and was the only member when
 * its flag went up.
 *
 * The node that leads also takes this as complete: member peers had shown the flag, and in
 * the epoch that ended none of those it heard did. The others have then added the step in a
 * job this node missed. And it calls the change off when the deadline epoch begins.
 *
 * A notice (g_notice) passes here: the node that leads has had the time every member needs
 * for one sync turn, plus two epochs, and still follows the given server. What this node
 * saw is then its own affair, and it takes its next result.
 *
 * @param closed_epoch the epoch that ended.
 * @param epoch        the epoch that begins.
 * @param peers        member peers in the closed epoch.
 * @param flagged      how many of them announced with the flag in it (all they sent).
 */
void udp_sync_change_on_epoch(uint64_t closed_epoch, uint64_t epoch, uint32_t peers, uint32_t flagged)
{
    taskENTER_CRITICAL();
    if ((g_change != CHANGE_NONE) && (g_change_flag_epoch != CHANGE_NO_EPOCH))
    {
        bool leads = (g_change == CHANGE_LEADS);
        bool heard = (peers > 0U) || (leads && (g_change_members <= 1U));
        if ((g_change_flag_epoch <= closed_epoch) && (flagged == peers) && heard)
        {
            g_change_apply = true;
            g_change_apply_late = false;
        }
        else if (leads)
        {
            if (g_change_flags_seen && (peers > 0U) && (flagged == 0U))
            {
                g_change_apply = true;
                g_change_apply_late = true;
            }
            else if (epoch >= g_change_deadline_epoch)
            {
                change_drop();
            }
        }
        if (flagged > 0U)
        {
            g_change_flags_seen = true;
        }
    }
    if (g_notice == NOTICE_UP)
    {
        if (g_notice_epoch == 0U)
        {
            g_notice_epoch = epoch + ((uint64_t)(peers + 1U) / BERPS_SUBEPOCH_COUNT) + 2U;
        }
        else if (epoch >= g_notice_epoch)
        {
            g_notice = NOTICE_PASSED;
        }
    }
    taskEXIT_CRITICAL();
}

/**
 * @brief Cycle job, in its adopt step: add the step of a change that is complete.
 *
 * The step moves the offset in force and a stored one alike, and the sync ladder's reference
 * with them: it is the fleet's step, not this node's. The given time server counts as home
 * and as the source of the clock, because the step was measured against it. A burst in
 * flight was measured across the step; it is dropped when it ends (sync_publish_offset).
 *
 * A step of more than one sub-epoch moves the node to another time line. Added in the job
 * in which the whole fleet adds it, the fleet moves as one: the node stays a member and the
 * caller moves the epochs it has stored (UDP_SYNC_CHANGE_MOVED). Added later, the node is
 * alone on the line it leaves: that is a leap, and the node joins again.
 *
 * @param[out] step_us receives the step that was added.
 * @return what happened to the clock.
 */
udp_sync_change_t udp_sync_change_apply(int64_t *step_us)
{
    udp_sync_change_t result = UDP_SYNC_CHANGE_NONE;

    taskENTER_CRITICAL();
    if (g_change_apply && (g_change != CHANGE_NONE))
    {
        int64_t step = g_change_step_us;
        g_time_offset_us += step;
        g_time_offset_pending_us += step;
        g_ladder_last_off += step;
        g_change_done_step_us = step;
        g_change_done_from = (g_change == CHANGE_FOLLOWS) ? g_change_from : 0U;
        result = UDP_SYNC_CHANGE_STEPPED;
        if ((step > SYNC_LEAP_US) || (step < -SYNC_LEAP_US))
        {
            g_time_offset_wait_epoch = 0U; /* it named an epoch of the line the node leaves */
            if (g_change_apply_late)
            {
                g_leap_pending = true;
            }
            else
            {
                result = UDP_SYNC_CHANGE_MOVED;
            }
        }
        g_clock_source = CLOCK_GIVEN;
        g_given_away = false;
        g_given_seen = false;
        g_change = CHANGE_NONE;
        g_change_flag_epoch = CHANGE_NO_EPOCH;
        g_change_generation++;
        g_changes_done++;
        *step_us = step;
    }
    g_change_apply = false;
    taskEXIT_CRITICAL();
    return result;
}

/**
 * @brief Time server: the step this node hands out. It does while its flag is up.
 *
 * @param[out] step receives the step.
 * @return true if a step is handed out.
 */
static bool change_hands_out(int64_t *step)
{
    taskENTER_CRITICAL();
    bool up = (g_change != CHANGE_NONE) && (g_change_flag_epoch != CHANGE_NO_EPOCH);
    *step = g_change_step_us;
    taskEXIT_CRITICAL();
    return up;
}

/** @brief Epoch task: has any node's announce carried the change flag within the last epoch? */
bool udp_sync_change_seen(void)
{
    taskENTER_CRITICAL();
    uint64_t seen = g_change_seen_raw_us;
    taskEXIT_CRITICAL();
    return (seen != 0U) && ((udp_sync_get_raw_time_us() - seen) < (uint64_t)BERPS_EPOCH_US);
}

/**
 * @brief Start the sync ladder anew: the next burst is due at once, at the shortest interval.
 *
 * Called by the cycle task when the member it asks is another one than before.
 */
static void ladder_restart(void)
{
    g_ladder_rung = 0;
    g_ladder_calm_count = 0;
    taskENTER_CRITICAL();
    g_last_result_raw_us = 0;
    taskEXIT_CRITICAL();
}

/**
 * @brief Cycle job, every cycle: the election.
 *
 * Decides whether this node serves time and who leads:
 *
 *   serving = it has a clock, and claims to be the time server or is one of the lowest members
 *   leader  = SELF  if it serves and comes before every server it hears
 *             PEER  else the server that comes first (server_comes_first)
 *             NONE  if it hears none
 *
 * A server that does not answer this node is passed over. A leader that claims to be the
 * time server is asked whatever the given time server does, and so is a fallback leader
 * that declares a clock of its own; another fallback leader is asked while the given time
 * server is away (target_kind).
 *
 * The election makes the clock-source transitions that follow from it while the given time
 * server is not asked: the node that leads itself runs on its own timer, and so does a node
 * without a clock (none yet, or a server clock given up) that has heard no server at all for
 * the hold time. A node that turns to another member starts its sync ladder anew; the return
 * to the given server keeps the ladder: all nodes add the same step in the same job, so none
 * has to catch up. When a claiming leader is gone the given server is marked away: the
 * fallback leader then leads on its own clock and brings the fleet back like after an outage.
 *
 * @param lowest_member this node is a member and one of the BERPS_TIME_SERVER_COUNT lowest
 *                      members in the election order.
 */
void udp_sync_elect(bool lowest_member)
{
    uint64_t now = udp_sync_get_raw_time_us();
    bool listened = listened_for_hold(now);
    bool heard_any; /* a live server, also one that does not answer */
    const time_server_t *first = servers_first(now, &heard_any);

    /* who serves, who leads, whom the next attempt asks */
    bool serving = udp_sync_has_clock() && (g_server_pcb != NULL) && (g_claims || lowest_member);
    leader_t leader = LEADER_NONE;
    bool leader_claims = false;
    bool leader_apart = false;  /* the leader's clock does not follow the given server */
    bool leader_change = false; /* the leader's announces carry the change flag */
    if (serving && ((first == NULL) || self_comes_first(first)))
    {
        leader = LEADER_SELF;
        leader_claims = g_claims;
    }
    else if (first != NULL)
    {
        leader = LEADER_PEER;
        leader_claims = server_claims(first);
        leader_apart = (first->status & BERPS_TIME_SERVER_SOURCE) != BERPS_TIME_SERVER_GIVEN;
        leader_change = (first->status & BERPS_TIME_SERVER_CHANGE) != 0U;
    }
    if (g_leader_claims && !leader_claims && !g_claims && !g_given_away)
    {
        /* the node that claimed to be the time server is gone: the given server counts as
           away. The fallback server is asked; the one that leads brings the fleet back to
           the given server in one step. */
        g_given_retry_period = given_retry_period_now();
        g_given_away = true;
    }
    if ((leader == LEADER_SELF) && !g_claims && !g_given_away && (g_clock_source == CLOCK_MEMBER))
    {
        /* this node takes the lead of a fleet that runs on a member's clock: the given server
           counts as away. The node leads on the clock it has, and brings the fleet back to the
           given server in one step. Its first retry is due in the next retry period. */
        g_given_retry_period = given_retry_period_now();
        g_given_away = true;
    }
    bool given_away = g_given_away;
    target_kind_t target = target_kind(leader, leader_claims, leader_apart, given_away);
    uint32_t member_asked = (target == TARGET_MEMBER) ? first->address : 0U;

    taskENTER_CRITICAL();
    g_leader = leader;
    g_leader_claims = leader_claims;
    g_leader_apart = leader_apart;
    g_leader_change = leader_change;
    g_leader_address = (leader == LEADER_PEER) ? first->address : 0U;
    if (leader == LEADER_PEER)
    {
        memcpy(g_leader_uid, first->uid, BERPS_UID_LEN);
    }
    clock_on_election(target, leader, !heard_any && listened);
    g_time_server_status = declared_status(serving, g_clock_source, given_away);
    taskEXIT_CRITICAL();
    change_on_election();

    if ((member_asked != 0U) && (member_asked != g_member_asked))
    {
        ladder_restart(); /* another member: ask it at once */
    }
    g_member_asked = member_asked;
}

/**
 * @brief The time-server status this node declares in its announces (BERPS_TIME_SERVER_*).
 *
 * Set by the election, so it is one consistent value: whether the node serves, and where
 * its clock came from at that instant.
 */
uint8_t udp_sync_time_server_status(void)
{
    return g_time_server_status;
}

/** @brief Does this node's time server answer? It does while the node declares a status. */
static bool time_server_serves(void)
{
    return g_time_server_status != BERPS_TIME_SERVER_NONE;
}

/** @brief Does this node's time server run on the node's own clock? */
static bool time_server_on_own_clock(void)
{
    return (g_time_server_status & BERPS_TIME_SERVER_SOURCE) == BERPS_TIME_SERVER_OWN;
}

/**
 * @brief Cycle job: the member whose time server this node asks, if it asks one.
 *
 * @param[out] uid receives that member's UID.
 * @return true while the node asks a member: one that claims to be the time server, the
 *         fallback on a clock of its own, or the fallback while the given time server is away.
 */
bool udp_sync_member_server(uint8_t uid[BERPS_UID_LEN])
{
    if (target_kind_now() != TARGET_MEMBER)
    {
        return false;
    }
    memcpy(uid, g_leader_uid, BERPS_UID_LEN);
    return true;
}

/**
 * @brief Is there a server an attempt could ask now?
 *
 * The given time server while it is home, or the leader if it is another node.
 */
bool udp_sync_wants_attempt(void)
{
    return target_kind_now() != TARGET_NONE;
}

/* ------------------------------------------------------------------ sync ladder */

/**
 * @brief Move the ladder after a published result and restart the due clock.
 *
 * Called by the cycle job, after it has applied the result's offset. Compares the offset
 * in force with the one of the previous good result.
 */
void udp_sync_ladder_update(void)
{
    if (g_sync_last_status == UDP_SYNC_OK)
    {
        int64_t off = udp_sync_get_offset_us();
        if (!g_ladder_have_last_off)
        {
            g_ladder_last_off = off;
            g_ladder_have_last_off = true;
        }
        else
        {
            int64_t step = llabs(off - g_ladder_last_off);
            g_ladder_last_off = off;
            if (step < SYNC_LADDER_CALM_US)
            {
                if (++g_ladder_calm_count >= SYNC_LADDER_CALM_N)
                {
                    if (g_ladder_rung < SYNC_LADDER_TOP_RUNG)
                    {
                        g_ladder_rung++;
                    }
                    g_ladder_calm_count = 0;
                }
            }
            else if (step > SYNC_LADDER_RESET_US)
            {
                g_ladder_rung = 0;
                g_ladder_calm_count = 0;
            }
            else
            {
                g_ladder_calm_count = 0;
            }
        }
    }
    else
    {
        g_ladder_rung = 0;
        g_ladder_calm_count = 0;
    }

    taskENTER_CRITICAL();
    g_last_result_raw_us = udp_sync_get_raw_time_us();
    taskEXIT_CRITICAL();
}

/**
 * @brief Has the node that leads the time to look at the given time server now?
 *
 * It follows the given server, holds no step, and a member's announce has carried the change
 * flag since its last result: that member has seen the given server's time step. One burst
 * shows whether this node sees it too (given_step_noticed).
 */
static bool change_look_wanted(void)
{
    if ((g_leader != LEADER_SELF) || g_claims || g_given_away || (g_change != CHANGE_NONE))
    {
        return false;
    }
    taskENTER_CRITICAL();
    bool wanted = (g_change_seen_raw_us != 0U) && (g_change_seen_raw_us > g_last_result_raw_us);
    taskEXIT_CRITICAL();
    return wanted;
}

/**
 * @brief Is an attempt due?
 *
 * When the ladder's interval has passed since the last result (measured on raw time). A
 * node that has nobody to ask is due at the pace of the top rung: its attempt publishes
 * "no server", which keeps its log lines coming. While the leader hands a step out that
 * this node does not hold yet, a burst at the leader is due whatever the ladder says; a
 * steady node still waits for its turn (sync_admitted), so the leader's server is asked by
 * one node per sub-epoch. And a burst is due on the node that leads when a member has seen
 * the given server's time step (change_look_wanted).
 */
bool udp_sync_is_due(void)
{
    if ((g_change == CHANGE_NONE) && g_leader_change && (target_kind_now() == TARGET_MEMBER))
    {
        return true;
    }
    if (change_look_wanted())
    {
        return true;
    }
    uint32_t rung = udp_sync_wants_attempt() ? g_ladder_rung : SYNC_LADDER_TOP_RUNG;

    taskENTER_CRITICAL();
    uint64_t last = g_last_result_raw_us;
    uint32_t interval = SYNC_LADDER_RUNG_US << rung;
    taskEXIT_CRITICAL();
    return (udp_sync_get_raw_time_us() - last) >= (uint64_t)interval;
}

/**
 * @brief Is the ladder above rung 0? Bursts are then spread over the members by rank.
 *
 * Not while the node that leads has to look at the given server (change_look_wanted): that
 * burst does not wait for its turn.
 */
bool udp_sync_is_steady(void)
{
    return (g_ladder_rung > 0U) && !change_look_wanted();
}

/* ------------------------------------------------------------------ receive hook */

/**
 * @brief Book one interrupt-stamp age into a statistic.
 *
 * @param st     statistic to update.
 * @param age_us age of the stamp, microseconds.
 */
static void udp_sync_rxs_add(udp_sync_rxs_t *st, uint32_t age_us)
{
    uint32_t b = 0U;
    st->n++;
    st->sum_us += age_us;
    if (age_us > st->max_us)
    {
        st->max_us = age_us;
    }
    while ((b < (UDP_SYNC_RXS_BINS - 1U)) && (age_us >= k_rxs_edge_us[b]))
    {
        b++;
    }
    st->bin[b]++;
}

/**
 * @brief Read 8 bytes as a big-endian 64-bit value.
 *
 * @param p the bytes.
 * @return the value.
 */
static uint64_t be64_read(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
    {
        v = (v << 8) | p[i];
    }
    return v;
}

/**
 * @brief Receive hook: keep the arrival time of a request for this node's time server.
 *
 * @param client  IPv4 source address of the request, network byte order.
 * @param t1      its transmit field.
 * @param arrival its raw arrival time.
 */
static void request_stamp_put(uint32_t client, uint64_t t1, uint64_t arrival)
{
    taskENTER_CRITICAL();
    request_stamp_t *stamp = &g_request_stamps[g_request_stamp_next % REQUEST_STAMPS];
    g_request_stamp_next++;
    stamp->client = client;
    stamp->t1 = t1;
    stamp->arrival_us = arrival;
    taskEXIT_CRITICAL();
}

/**
 * @brief Responder: take the arrival time the hook kept for a request.
 *
 * @param client       IPv4 source address of the request, network byte order.
 * @param t1           its transmit field.
 * @param[out] arrival receives its raw arrival time.
 * @return false if the hook did not keep one (the ring was overrun).
 */
static bool request_stamp_take(uint32_t client, uint64_t t1, uint64_t *arrival)
{
    bool found = false;

    taskENTER_CRITICAL();
    for (uint32_t i = 0; (i < REQUEST_STAMPS) && !found; i++)
    {
        request_stamp_t *stamp = &g_request_stamps[i];
        if ((stamp->arrival_us != 0U) && (stamp->client == client) && (stamp->t1 == t1))
        {
            *arrival = stamp->arrival_us;
            stamp->arrival_us = 0U;
            found = true;
        }
    }
    taskEXIT_CRITICAL();
    return found;
}

/**
 * @brief Called by the Ethernet driver for every received frame, before the IP stack.
 *
 * Gives the three time-critical receivers their arrival time:
 *  - an announce (UDP to BERPS_ANNOUNCE_PORT, exact size) is queued with its arrival time
 *    and its source address for the cycle job;
 *  - a request for this node's time server (UDP to SYNC_PORT and to this node's address,
 *    while it serves) gets its arrival time kept for the responder;
 *  - the awaited NTP reply (UDP from SYNC_PORT, echoing the request's time stamp) gets its
 *    arrival time latched for the sync worker.
 *
 * @param frame          Ethernet frame.
 * @param len            its length.
 * @param isr_stamp_lo32 raw timer value the Ethernet interrupt took for this frame, or NULL;
 *                       without it the arrival time is the clock read here.
 */
void udp_sync_rx_arrival_hook(const uint8_t *frame, uint16_t len, const uint32_t *isr_stamp_lo32)
{
    if (frame == NULL)
    {
        return;
    }
    g_any_frame_received = true;

    uint64_t arrival = udp_sync_get_raw_time_us();
    uint32_t stamp_age_us = 0U;
    if (isr_stamp_lo32 != NULL)
    {
        stamp_age_us = (uint32_t)arrival - *isr_stamp_lo32;
        arrival -= (uint64_t)stamp_age_us;
        g_rxs_isr++;
        udp_sync_rxs_add(&g_rxs_all, stamp_age_us);
    }
    else
    {
        g_rxs_fallback++;
    }

    /* Ethernet (14) + IPv4 (ihl) + UDP (8) */
    if (len < 14U + 20U + 8U)
    {
        return;
    }
    if (frame[12] != 0x08U || frame[13] != 0x00U || frame[23] != 17U)
    {
        return; /* not IPv4 or not UDP */
    }
    uint32_t ihl = (uint32_t)(frame[14] & 0x0FU) * 4U;
    if (ihl < 20U || len < 14U + ihl + 8U)
    {
        return;
    }
    uint32_t udp = 14U + ihl;
    uint32_t payload = udp + 8U;
    uint16_t src_port = (uint16_t)((frame[udp] << 8) | frame[udp + 1U]);
    uint16_t dst_port = (uint16_t)((frame[udp + 2U] << 8) | frame[udp + 3U]);
    uint16_t udp_len = (uint16_t)((frame[udp + 4U] << 8) | frame[udp + 5U]);

    uint32_t source;
    memcpy(&source, &frame[26], sizeof(source)); /* IPv4 source address, network byte order */

    if (dst_port == BERPS_ANNOUNCE_PORT)
    {
        if (udp_len == 8U + (uint16_t)sizeof(berps_announce_packet_t) &&
            len >= udp + (uint32_t)udp_len)
        {
            (void)berps_announce_fifo_push(arrival, source, &frame[payload],
                                           (uint16_t)sizeof(berps_announce_packet_t));
        }
        return;
    }

    if (dst_port == SYNC_PORT)
    {
        if (time_server_serves() && (udp_len == 8U + NTP_PKT_LEN) && (len >= payload + NTP_PKT_LEN) &&
            ((frame[payload] & 0x07U) == NTP_MODE_CLIENT) &&
            (memcmp(&frame[30], g_my_ip, sizeof(g_my_ip)) == 0)) /* IPv4 destination */
        {
            request_stamp_put(source, be64_read(&frame[payload + NTP_OFF_TRANSMIT]), arrival);
        }
        return;
    }

    if (!g_reply_awaited || src_port != SYNC_PORT || len < payload + NTP_PKT_LEN)
    {
        return;
    }
    if (be64_read(&frame[payload + NTP_OFF_ORIGINATE]) != g_reply_expected_t1)
    {
        return; /* a reply to another exchange */
    }
    taskENTER_CRITICAL();
    g_reply_arrival_us = arrival;
    g_reply_awaited = false;
    taskEXIT_CRITICAL();
    if (isr_stamp_lo32 != NULL)
    {
        udp_sync_rxs_add(&g_rxs_sync, stamp_age_us);
    }
}

/* ------------------------------------------------------------------ NTP client */

/**
 * @brief Convert an NTP time stamp to microseconds since 1970.
 *
 * @param p      the 8 time-stamp bytes of the packet.
 * @param out_us receives the value.
 * @return false for an unset stamp or one before 1970.
 */
static bool ntp_ts_to_us(const uint8_t *p, uint64_t *out_us)
{
    uint32_t secs = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                    ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    uint32_t frac = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
                    ((uint32_t)p[6] << 8) | (uint32_t)p[7];
    if (secs == 0U && frac == 0U)
    {
        return false;
    }
    uint64_t us = (uint64_t)secs * 1000000ULL + (((uint64_t)frac * 1000000ULL) >> 32);
    if (us < NTP_UNIX_OFFSET_US)
    {
        return false;
    }
    *out_us = us - NTP_UNIX_OFFSET_US;
    return true;
}

/**
 * @brief Write microseconds since 1970 as an NTP time stamp.
 *
 * The fraction is rounded up, so ntp_ts_to_us gives the same microsecond back.
 *
 * @param p  receives the 8 time-stamp bytes.
 * @param us microseconds since 1970.
 */
static void ntp_us_to_ts(uint8_t *p, uint64_t us)
{
    uint64_t ntp_us = us + NTP_UNIX_OFFSET_US;
    uint32_t secs = (uint32_t)(ntp_us / 1000000ULL);
    uint32_t frac = (uint32_t)((((ntp_us % 1000000ULL) << 32) + 999999ULL) / 1000000ULL);
    for (int i = 0; i < 4; i++)
    {
        p[i] = (uint8_t)(secs >> (8 * (3 - i)));
        p[4 + i] = (uint8_t)(frac >> (8 * (3 - i)));
    }
}

/**
 * @brief Build an NTPv4 client request.
 *
 * The raw send time goes into the transmit field; the server echoes it in the originate
 * field, which is how a reply is matched to its request.
 *
 * @param pkt   buffer of NTP_PKT_LEN bytes.
 * @param t1_us raw local send time.
 */
static void ntp_build_request(uint8_t pkt[NTP_PKT_LEN], uint64_t t1_us)
{
    memset(pkt, 0, NTP_PKT_LEN);
    pkt[0] = 0x20U | NTP_MODE_CLIENT; /* LI 0, version 4, mode 3 (client) */
    for (int i = 0; i < 8; i++)
    {
        pkt[NTP_OFF_TRANSMIT + i] = (uint8_t)(t1_us >> (8 * (7 - i)));
    }
}

/**
 * @brief Is this packet a usable reply of a server?
 *
 * @param reply received packet of NTP_PKT_LEN bytes.
 * @return false for a non-server mode or a kiss-of-death (stratum 0).
 */
static bool ntp_is_server_reply(const uint8_t *reply)
{
    return ((reply[0] & 0x07U) == NTP_MODE_SERVER) && (reply[1] != 0U);
}

/**
 * @brief Open the NTP socket if it is not open.
 *
 * @return UDP_SYNC_OK, or the step that failed.
 */
static udp_sync_status_t sync_socket_open(void)
{
    if (g_sync_sock >= 0)
    {
        return UDP_SYNC_OK;
    }
    g_sync_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_sync_sock < 0)
    {
        return UDP_SYNC_SOCKET_INIT_FAIL;
    }
    struct timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = SYNC_RECV_TIMEOUT_US;
    if (setsockopt(g_sync_sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        lwip_close(g_sync_sock);
        g_sync_sock = -1;
        return UDP_SYNC_SOCKET_SET_FAIL;
    }
    return UDP_SYNC_OK;
}

/**
 * @brief Point the following exchanges at a server.
 *
 * @param address its IPv4 address, network byte order.
 */
static void sync_server_set(uint32_t address)
{
    memset(&g_sync_server_addr, 0, sizeof(g_sync_server_addr));
    g_sync_server_addr.sin_family = AF_INET;
    g_sync_server_addr.sin_port = htons(SYNC_PORT);
    g_sync_server_addr.sin_addr.s_addr = address;
}

/** @brief Discard replies still queued on the socket. */
static void sync_socket_drain(void)
{
    uint8_t scratch[NTP_PKT_LEN];
    while (recvfrom(g_sync_sock, scratch, sizeof(scratch), MSG_DONTWAIT, NULL, NULL) > 0)
    {
    }
}

/**
 * @brief Send one request.
 *
 * @param t1 raw send time carried in the request.
 * @return true if the request was handed to the stack.
 */
static bool sync_send_request(uint64_t t1)
{
    uint8_t req[NTP_PKT_LEN];
    ntp_build_request(req, t1);
    return sendto(g_sync_sock, req, sizeof(req), 0,
                  (struct sockaddr *)&g_sync_server_addr,
                  sizeof(g_sync_server_addr)) == (int)sizeof(req);
}

/**
 * @brief Probe: one exchange that only asks whether a server answers.
 *
 * Changes no clock state.
 *
 * @param address the server's IPv4 address, network byte order.
 * @return UDP_SYNC_OK if the server answered this request, UDP_SYNC_RECV_FAIL if it did
 *         not, another status if the request could not be sent.
 */
static udp_sync_status_t sync_probe(uint32_t address)
{
    udp_sync_status_t status = sync_socket_open();
    if (status != UDP_SYNC_OK)
    {
        return status;
    }
    sync_server_set(address);
    sync_socket_drain();

    uint64_t t1 = udp_sync_get_raw_time_us();
    if (!sync_send_request(t1))
    {
        return UDP_SYNC_SEND_FAIL;
    }
    for (;;)
    {
        uint8_t reply[NTP_PKT_LEN];
        int n = recvfrom(g_sync_sock, reply, sizeof(reply), 0, NULL, NULL);
        if (n != (int)NTP_PKT_LEN)
        {
            return UDP_SYNC_RECV_FAIL; /* timeout */
        }
        if (ntp_is_server_reply(reply) && (be64_read(&reply[NTP_OFF_ORIGINATE]) == t1))
        {
            return UDP_SYNC_OK;
        }
    }
}

/** What one burst measured. */
typedef struct
{
    int answered;       /* exchanges with a usable reply */
    uint8_t stratum;    /* stratum of the last usable reply */
    int64_t offset;     /* of the exchange with the smallest round trip */
    int64_t rtt;        /* that round trip */
    int64_t rtt_worst;  /* the largest round trip */
    int64_t offset5;    /* the same pick among the first five exchanges */
    int64_t rtt5;       /* INT64_MAX if none of the first five was answered */
    bool has_step;      /* the usable replies carried the step of a change ... */
    int64_t step;       /* ... this one */
    bool step_mixed;    /* they did not all say the same about a step */
} sync_burst_t;

/**
 * @brief One exchange of a burst: request, matching reply, offset and round trip.
 *
 *   offset = ((t2 - t1) + (t3 - t4)) / 2      rtt = (t4 - t1) - (t3 - t2)
 *
 * t1 raw send time, t2/t3 the server's receive and transmit stamps, t4 the raw arrival
 * time latched by the receive hook (the clock read after recvfrom if the hook missed it).
 * The reply's leap indicator and step are noted; the caller decides whether they count.
 *
 * @param index  number of the exchange within the burst.
 * @param burst  running result of the burst, updated if the exchange was answered.
 * @return false only if the request could not be sent.
 */
static bool sync_exchange(int index, sync_burst_t *burst)
{
    sync_socket_drain();

    uint64_t t1 = udp_sync_get_raw_time_us();
    taskENTER_CRITICAL();
    g_reply_arrival_us = 0;
    g_reply_expected_t1 = t1;
    g_reply_awaited = true;
    taskEXIT_CRITICAL();

    if (!sync_send_request(t1))
    {
        return false;
    }
    for (;;)
    {
        uint8_t reply[NTP_PKT_LEN];
        int n = recvfrom(g_sync_sock, reply, sizeof(reply), 0, NULL, NULL);

        taskENTER_CRITICAL();
        uint64_t t4 = g_reply_arrival_us;
        taskEXIT_CRITICAL();
        if (t4 == 0)
        {
            t4 = udp_sync_get_raw_time_us();
        }
        if (n != (int)NTP_PKT_LEN)
        {
            return true; /* timeout: this exchange stays unanswered */
        }
        uint64_t t2;
        uint64_t t3;
        if (!ntp_is_server_reply(reply) ||
            (be64_read(&reply[NTP_OFF_ORIGINATE]) != t1) ||
            !ntp_ts_to_us(&reply[NTP_OFF_RECEIVE], &t2) ||
            !ntp_ts_to_us(&reply[NTP_OFF_TRANSMIT], &t3))
        {
            continue; /* not the reply to this request, or unusable: keep waiting */
        }
        if (g_reply_arrival_us == 0)
        {
            g_hook_miss_count++;
        }
        int64_t rtt = ((int64_t)t4 - (int64_t)t1) - ((int64_t)t3 - (int64_t)t2);
        int64_t offset = (((int64_t)t2 - (int64_t)t1) + ((int64_t)t3 - (int64_t)t4)) / 2;
        if (rtt < burst->rtt)
        {
            burst->rtt = rtt;
            burst->offset = offset;
        }
        if (rtt > burst->rtt_worst)
        {
            burst->rtt_worst = rtt;
        }
        if (index < 5 && rtt < burst->rtt5)
        {
            burst->rtt5 = rtt;
            burst->offset5 = offset;
        }
        bool has_step = ((reply[0] >> 6) == NTP_LEAP_STEP);
        int64_t step = has_step ? (int64_t)be64_read(&reply[NTP_OFF_STEP]) : 0;
        if (burst->answered == 0)
        {
            burst->has_step = has_step;
            burst->step = step;
        }
        else if ((has_step != burst->has_step) || (step != burst->step))
        {
            burst->step_mixed = true;
        }
        burst->stratum = reply[1];
        burst->answered++;
        return true;
    }
}

/**
 * @brief Has the given time server's time stepped against the fleet's? Then the result is not taken.
 *
 * A node with a clock that sees a step of more than SYNC_LADDER_RESET_US at the given server
 * would follow it alone, and the fleet one node after the other. Instead:
 *
 *   the node that leads the time   marks the given server away and stays on the clock it has.
 *                                  All nodes then ask it, and it brings the fleet to the given
 *                                  server's time in one step (the change).
 *   a node whose leader follows    raises its flag (g_notice), so that the leader looks at
 *   the given server               once, and keeps its clock. If the leader stays where it
 *                                  is, the notice passes and the node takes its next result.
 *   a node without a leader        takes the result.
 *
 * A result without such a step ends a notice. Called inside a critical section.
 *
 * @param offset      the burst's offset.
 * @param answered_by the kind of server that answered.
 * @return true if the result must not be taken.
 */
static bool given_step_noticed(int64_t offset, target_kind_t answered_by)
{
    if ((answered_by != TARGET_GIVEN) || !udp_sync_has_clock() || g_claims)
    {
        return false;
    }
    int64_t step = offset - g_time_offset_us;
    if ((step <= SYNC_LADDER_RESET_US) && (step >= -SYNC_LADDER_RESET_US))
    {
        g_notice = NOTICE_NONE;
        return false;
    }
    if (g_leader == LEADER_SELF)
    {
        g_given_retry_period = given_retry_period_now(); /* its first retry is due in the next period */
        g_given_seen = false;
        g_given_away = true;
        return true;
    }
    if ((g_leader == LEADER_PEER) && !g_leader_claims && !g_leader_apart)
    {
        if (g_notice == NOTICE_PASSED)
        {
            g_notice = NOTICE_NONE;
            return false;
        }
        if (g_notice == NOTICE_NONE)
        {
            g_notice = NOTICE_UP;
            g_notice_epoch = 0U;
        }
        return true;
    }
    return false;
}

/**
 * @brief Publish an answered burst: its offset and the clock source, in one step.
 *
 * The offset becomes the clock at once for a node without a clock and for a step of more
 * than one sub-epoch (a leap; the cycle job then resets the membership).
 * Otherwise it is stored for the cycle job, so the clock does not step inside a cycle; the
 * first offset of another server than before waits there for the next epoch, and so does
 * every offset that follows while it waits. An answer of the given server brings it home.
 *
 * A burst during which the step of a change was added to the clock is dropped: its offset
 * was measured partly before that step. So is one that shows a step of the given server's
 * time against the fleet's (given_step_noticed).
 *
 * @param offset      the burst's offset.
 * @param answered_by the kind of server that answered.
 * @param new_server  this is the first answered burst of that server.
 * @param generation  g_change_generation when the burst began.
 * @return false if the burst was dropped.
 */
static bool sync_publish_offset(int64_t offset, target_kind_t answered_by, bool new_server,
                                uint32_t generation)
{
    bool published = false;

    taskENTER_CRITICAL();
    if ((generation == g_change_generation) && !given_step_noticed(offset, answered_by))
    {
        int64_t step = offset - g_time_offset_us;
        bool leaped = (step > SYNC_LEAP_US) || (step < -SYNC_LEAP_US);
        if (udp_sync_has_clock() && !leaped)
        {
            if (new_server)
            {
                uint64_t now = (uint64_t)((int64_t)udp_sync_get_raw_time_us() + g_time_offset_us);
                g_time_offset_wait_epoch = (now / (uint64_t)BERPS_EPOCH_US) + 1U;
            }
            g_time_offset_pending_us = offset;
            g_time_offset_is_pending = true;
        }
        else
        {
            g_time_offset_us = offset;
            g_time_offset_is_pending = false;
            g_time_offset_wait_epoch = 0U;
            if (leaped)
            {
                g_leap_pending = true;
            }
        }
        clock_on_burst_answered(answered_by);
        if (answered_by == TARGET_GIVEN)
        {
            g_given_away = false; /* it is home */
        }
        published = true;
    }
    taskEXIT_CRITICAL();
    return published;
}

/**
 * @brief Measure with a burst: SYNC_ROUNDTRIPS exchanges; the one with the smallest round
 *        trip gives the offset.
 *
 * Queueing only ever adds delay, so the least delayed exchange is the least biased one.
 * A request that cannot be sent ends the burst; if it was meant for the given time server
 * while that is home, the server clock is given up. Nothing is published here.
 *
 * @param target     the server to ask.
 * @param[out] burst receives what the burst measured.
 * @return UDP_SYNC_OK if at least one exchange was answered.
 */
static udp_sync_status_t sync_burst_measure(sync_target_t target, sync_burst_t *burst)
{
    udp_sync_status_t status = sync_socket_open();
    if (status != UDP_SYNC_OK)
    {
        return status;
    }
    sync_server_set(target.address);

    *burst = (sync_burst_t){.answered = 0, .stratum = 0, .offset = 0, .rtt = INT64_MAX,
                            .rtt_worst = INT64_MIN, .offset5 = 0, .rtt5 = INT64_MAX,
                            .has_step = false, .step = 0, .step_mixed = false};
    for (int i = 0; i < SYNC_ROUNDTRIPS; i++)
    {
        if (!sync_exchange(i, burst))
        {
            lwip_close(g_sync_sock);
            g_sync_sock = -1;
            if ((target.kind == TARGET_GIVEN) && !g_given_away)
            {
                clock_on_server_given_up();
            }
            return UDP_SYNC_SEND_FAIL;
        }
    }

    if (burst->answered == 0)
    {
        return UDP_SYNC_RECV_FAIL;
    }

    g_last_rtt_us = (int32_t)burst->rtt;
    g_last_n = burst->answered;
    g_last_rtt_margin_us = (int32_t)(burst->rtt_worst - burst->rtt);
    if (burst->rtt5 != INT64_MAX)
    {
        g_last_rtt5_us = (int32_t)burst->rtt5;
        g_last_doff_us = (int32_t)(burst->offset - burst->offset5);
    }
    else
    {
        g_last_rtt5_us = -1;
        g_last_doff_us = 0;
    }
    return UDP_SYNC_OK;
}

/**
 * @brief Burst: measure, and publish the offset.
 *
 * A member's time server may hand out the step of a change with its replies
 * (change_on_member_burst); what the given time server puts into those bytes is not read.
 * If the replies of one burst disagree about the step, the server started or stopped
 * handing it out within the burst: it may have stepped its clock in between, so the burst
 * counts as answered and its offset is not taken. The same holds for a server that is
 * behind this node by a step this node has added already.
 *
 * @param target     the server to ask.
 * @param new_server no burst of this server has been answered yet.
 * @return UDP_SYNC_OK if at least one exchange was answered.
 */
static udp_sync_status_t sync_burst(sync_target_t target, bool new_server)
{
    uint32_t generation = g_change_generation;
    sync_burst_t burst;
    udp_sync_status_t status = sync_burst_measure(target, &burst);
    if (status != UDP_SYNC_OK)
    {
        return status;
    }

    if (target.kind == TARGET_MEMBER)
    {
        if (burst.step_mixed || !change_on_member_burst(target.address, burst.has_step, burst.step))
        {
            return UDP_SYNC_OK;
        }
    }
    if (sync_publish_offset(burst.offset, target.kind, new_server, generation))
    {
        g_upstream_stratum = burst.stratum;
    }
    g_sync_count++;
    return UDP_SYNC_OK;
}

/* ------------------------------------------------------------------ NTP server */

/**
 * @brief Stratum this node's time server reports: one below its own server, or the stratum
 *        of a free-running clock.
 */
static uint8_t time_server_stratum(void)
{
    if (time_server_on_own_clock())
    {
        return NTP_STRATUM_OWN;
    }
    uint8_t upstream = g_upstream_stratum;
    return ((upstream == 0U) || (upstream >= 15U)) ? 15U : (uint8_t)(upstream + 1U);
}

/**
 * @brief Build an NTPv4 server reply, all but its transmit stamp.
 *
 * While this node hands out the step of a change, the leap indicator is NTP_LEAP_STEP and
 * the eight bytes of root delay and root dispersion, which are zero otherwise, hold the
 * step. The time stamps are those of the clock the node runs on, in both cases.
 *
 * @param reply   buffer of NTP_PKT_LEN bytes.
 * @param request the request it answers.
 * @param t2_us   arrival time of the request on this node's clock.
 */
static void ntp_build_reply(uint8_t reply[NTP_PKT_LEN], const uint8_t request[NTP_PKT_LEN],
                            uint64_t t2_us)
{
    int64_t step;

    memset(reply, 0, NTP_PKT_LEN);
    reply[0] = 0x20U | NTP_MODE_SERVER; /* LI 0, version 4, mode 4 (server) */
    reply[1] = time_server_stratum();
    reply[2] = request[2];             /* poll interval, echoed */
    reply[3] = (uint8_t)-20;           /* precision: 2^-20 s, about a microsecond */
    if (change_hands_out(&step))
    {
        reply[0] |= (uint8_t)(NTP_LEAP_STEP << 6);
        for (int i = 0; i < 8; i++)
        {
            reply[NTP_OFF_STEP + i] = (uint8_t)((uint64_t)step >> (8 * (7 - i)));
        }
    }
    if (time_server_on_own_clock())
    {
        memcpy(&reply[12], "LOCL", 4U); /* reference: the local clock */
    }
    else
    {
        memcpy(&reply[12], &g_last_target.address, 4U); /* reference: the server this node asks */
    }
    ntp_us_to_ts(&reply[16], t2_us); /* reference time */
    memcpy(&reply[NTP_OFF_ORIGINATE], &request[NTP_OFF_TRANSMIT], 8U);
    ntp_us_to_ts(&reply[NTP_OFF_RECEIVE], t2_us);
}

/**
 * @brief The time server: lwIP calls this for every datagram to SYNC_PORT (its thread).
 *
 * Answers a client request while this node serves time:
 *   t2  arrival of the request, from the stamp the Ethernet interrupt took (kept by the
 *       receive hook);
 *   t3  the clock read immediately before the reply is handed to the driver.
 * Both use one reading of the offset. A request the hook kept no stamp for is not answered:
 * it was not addressed to this node, or the hook's ring was overrun.
 *
 * @param arg  unused.
 * @param pcb  the server's pcb.
 * @param p    the datagram; freed here.
 * @param addr its source address.
 * @param port its source port.
 */
static void time_server_on_request(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                                   const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    uint8_t request[NTP_PKT_LEN];
    uint64_t arrival = 0;
    bool usable = time_server_serves() && (p->tot_len == NTP_PKT_LEN) &&
                  (pbuf_copy_partial(p, request, NTP_PKT_LEN, 0) == NTP_PKT_LEN) &&
                  ((request[0] & 0x07U) == NTP_MODE_CLIENT);
    pbuf_free(p);
    if (!usable)
    {
        return;
    }
    if (!request_stamp_take(ip4_addr_get_u32(ip_2_ip4(addr)), be64_read(&request[NTP_OFF_TRANSMIT]),
                            &arrival))
    {
        g_request_stamp_miss++;
        return;
    }

    struct pbuf *reply = pbuf_alloc(PBUF_TRANSPORT, NTP_PKT_LEN, PBUF_RAM);
    if (reply == NULL)
    {
        return;
    }
    int64_t offset = udp_sync_get_offset_us();
    uint8_t *pkt = (uint8_t *)reply->payload;
    ntp_build_reply(pkt, request, (uint64_t)((int64_t)arrival + offset));
    ntp_us_to_ts(&pkt[NTP_OFF_TRANSMIT], (uint64_t)((int64_t)udp_sync_get_raw_time_us() + offset));
    (void)udp_sendto(pcb, reply, addr, port);
    pbuf_free(reply);
    g_requests_served++;
}

/**
 * @brief Open this node's time server: bind SYNC_PORT. Called once by the cycle task.
 *
 * The port is bound on every node; requests are answered only while the node serves.
 */
void udp_sync_time_server_init(void)
{
    berps_get_uid(g_my_uid);
    berps_get_ip(g_my_ip);
    g_my_priority = berps_get_priority();
    g_claims = (g_my_priority == 255U); /* not in the node list: there to serve time */
    g_given_away = g_claims;            /* such a node never asks the given time server */

    LOCK_TCPIP_CORE();
    if (g_server_pcb == NULL)
    {
        g_server_pcb = udp_new();
        if (g_server_pcb != NULL)
        {
            if (udp_bind(g_server_pcb, IP_ADDR_ANY, SYNC_PORT) == ERR_OK)
            {
                udp_recv(g_server_pcb, time_server_on_request, NULL);
            }
            else
            {
                udp_remove(g_server_pcb);
                g_server_pcb = NULL;
            }
        }
    }
    UNLOCK_TCPIP_CORE();
}

/* ------------------------------------------------------------------ sync worker */

/** @brief The server asked has answered a burst: its failure counts start anew. */
static void target_on_answered(void)
{
    g_target_answered = true;
    g_miss_count = 0;
    probe_mode_leave();
}

/**
 * @brief Pick whom an attempt asks, by the rule of target_kind.
 *
 * @return the leader if it is another node that claims to be the time server or runs on a
 *         clock of its own; else the given server while it is home; else the leader if it
 *         is another node; else nobody.
 */
static sync_target_t sync_pick_target(void)
{
    sync_target_t target = {TARGET_NONE, 0U};

    taskENTER_CRITICAL();
    target.kind = target_kind(g_leader, g_leader_claims, g_leader_apart, g_given_away);
    uint32_t leader_address = g_leader_address;
    taskEXIT_CRITICAL();

    if (target.kind == TARGET_MEMBER)
    {
        target.address = leader_address;
    }
    else if (target.kind == TARGET_GIVEN)
    {
        target.address = given_server_address();
    }
    return target;
}

/**
 * @brief One attempt at a server: a burst, or in probe mode a probe that turns into a burst
 *        when answered.
 *
 * The first attempt at another server than the last one is a full burst. A server that
 * answers probes but leaves SYNC_MAX_MISSES full bursts in a row without one reply is given
 * up like one that does not answer: the given server is away, a member's falls silent.
 *
 * @param target the server to ask.
 * @param t0     receives the raw time the burst (not the probe) started at.
 * @return the attempt's status.
 */
static udp_sync_status_t sync_attempt(sync_target_t target, uint32_t *t0)
{
    if ((target.kind != g_last_target.kind) || (target.address != g_last_target.address))
    {
        g_last_target = target; /* another server: nothing is known about it */
        g_target_answered = false;
        g_miss_count = 0;
        probe_mode_leave();
    }
    if (udp_sync_is_probing())
    {
        udp_sync_status_t probe = sync_probe(target.address);
        if (probe != UDP_SYNC_OK)
        {
            return probe;
        }
        probe_mode_leave(); /* the server answers again: back to bursts */
        *t0 = udp_sync_get_raw_time_lo32();
    }

    udp_sync_status_t status = sync_burst(target, !g_target_answered);
    if (status == UDP_SYNC_OK)
    {
        target_on_answered();
    }
    else if (status == UDP_SYNC_RECV_FAIL)
    {
        g_miss_count++;
        if (g_miss_count >= SYNC_MAX_MISSES)
        {
            g_miss_count = 0;
            g_sync_count = 0;
            status = UDP_SYNC_RESET; /* sync_on_attempt_failed gives the server up */
        }
    }
    return status;
}

/**
 * @brief The retry of the given time server: a probe and, if it is answered, a burst.
 *
 * On the node that leads the time the burst only measures: the node stays on its own clock
 * and decides whether to hand the step out (change_on_given_measured). On every other node
 * an answered burst brings the given server home. Until then nothing changes: the node
 * keeps its member, its counts and its clock.
 *
 * @param t0 receives the raw time the burst started at.
 * @return UDP_SYNC_OK if the given server is home again, with its offset published.
 */
static udp_sync_status_t sync_retry_given(uint32_t *t0)
{
    sync_target_t given = {TARGET_GIVEN, given_server_address()};
    udp_sync_status_t status = UDP_SYNC_RECV_FAIL;

    g_given_retry_period = given_retry_period_now();
    if (given_server_resolved() && (sync_probe(given.address) == UDP_SYNC_OK))
    {
        *t0 = udp_sync_get_raw_time_lo32();
        if (g_leader == LEADER_SELF)
        {
            sync_burst_t burst;
            if (sync_burst_measure(given, &burst) == UDP_SYNC_OK)
            {
                change_on_given_measured(burst.offset);
            }
            return UDP_SYNC_RECV_FAIL; /* not home: the fleet returns with the change */
        }
        status = sync_burst(given, true);
        if (status == UDP_SYNC_OK)
        {
            g_last_target = given;
            target_on_answered();
        }
    }
    return status;
}

/**
 * @brief Probe the member's server that fell silent: one exchange per retry period.
 *
 * An answer takes the mark away; the election may pick that server again.
 */
static void sync_probe_silent(void)
{
    uint32_t silent = g_silent_server;

    g_silent_probe_period = given_retry_period_now();
    if (sync_probe(silent) == UDP_SYNC_OK)
    {
        g_silent_server = 0U;
    }
}

/**
 * @brief Worker step: the probes of a retry period.
 *
 * The member's server that fell silent first, then the given time server.
 *
 * @param t0 receives the raw time the given server's burst started at.
 * @return true if the given server came home: its burst is a result to publish.
 */
static bool worker_retry(uint32_t *t0)
{
    bool home = false;

    g_given_probe_in_flight = true;
    if (silent_probe_due())
    {
        sync_probe_silent();
    }
    if (udp_sync_given_retry_due())
    {
        home = (sync_retry_given(t0) == UDP_SYNC_OK);
    }
    g_given_probe_in_flight = false;
    return home;
}

/**
 * @brief Worker step: one attempt at the server the node asks.
 *
 * @param t0 receives the raw time the burst (not the probe) started at.
 * @return the attempt's status; UDP_SYNC_NO_SERVER if there is nobody to ask.
 */
static udp_sync_status_t worker_attempt(uint32_t *t0)
{
    sync_target_t target = sync_pick_target();

    g_given_probe_in_flight = false;
    if (target.kind == TARGET_NONE)
    {
        g_last_n = 0; /* the log line of this result shows that nobody was asked */
        g_last_target = target; /* whoever is asked next is a new server */
        return UDP_SYNC_NO_SERVER;
    }
    udp_sync_status_t status = sync_attempt(target, t0);
    if (status != UDP_SYNC_OK)
    {
        sync_on_attempt_failed(target, status);
    }
    return status;
}

/**
 * @brief Worker step: publish a result for the cycle job.
 *
 * @param status   the attempt's status.
 * @param duration raw time the burst took, microseconds.
 */
static void worker_publish(udp_sync_status_t status, uint32_t duration)
{
    if ((status == UDP_SYNC_OK) && (g_last_n == SYNC_ROUNDTRIPS))
    {
        g_last_sync_duration_us = duration; /* complete bursts only: no timeouts inside */
    }
    g_sync_last_status = status;
    g_sync_result_seq++;
    g_attempt_in_flight = false;
}

/**
 * @brief The sync worker task: waits for a request, runs one attempt, publishes the result.
 *
 * An attempt is the probes of the retry period when they are due (a silent member's probe,
 * the given time server's retry), else a probe or burst at the server the node asks.
 * Publishing means: status, a new result sequence number, and "no attempt in flight". The
 * cycle job sees the new sequence number and applies the result. The probes of a retry
 * period publish nothing, unless they bring the given server home.
 *
 * @param arg unused.
 */
void udp_sync_worker(void const *arg)
{
    (void)arg;
    g_sync_worker = osThreadGetId();

    for (;;)
    {
        osSignalWait(UDP_SYNC_GO_SIGNAL, osWaitForever);

        uint32_t t0 = udp_sync_get_raw_time_lo32();
        if (!udp_sync_probe_due())
        {
            udp_sync_status_t status = worker_attempt(&t0);
            worker_publish(status, udp_sync_get_raw_time_lo32() - t0);
        }
        else if (worker_retry(&t0))
        {
            worker_publish(UDP_SYNC_OK, udp_sync_get_raw_time_lo32() - t0);
        }
        else
        {
            g_attempt_in_flight = false; /* nothing to publish */
        }
    }
}

/** @brief Ask the worker for one attempt. Callers check udp_sync_is_busy() first. */
void udp_sync_request(void)
{
    if (g_sync_worker == NULL)
    {
        return;
    }
    g_given_probe_in_flight = udp_sync_probe_due();
    g_attempt_in_flight = true;
    osSignalSet(g_sync_worker, UDP_SYNC_GO_SIGNAL);
}

/** @brief Is an attempt requested or running? */
bool udp_sync_is_busy(void)
{
    return g_attempt_in_flight;
}

/**
 * @brief Is a full burst requested or running?
 *
 * Not while the worker only probes: a probe is a single frame.
 */
bool udp_sync_burst_in_flight(void)
{
    return g_attempt_in_flight && !udp_sync_is_probing() && !g_given_probe_in_flight;
}

/** @brief Sequence number of the last published result; changes once per attempt. */
uint32_t udp_sync_result_seq(void)
{
    return g_sync_result_seq;
}

/** @brief Status of the last published attempt. */
udp_sync_status_t udp_sync_last_status(void)
{
    return g_sync_last_status;
}

/* ------------------------------------------------------------------ diagnostics */

/** @brief Clock source for the status line: 0 never, 1 given, 2 member, 3 own, 4 lost. */
uint8_t udp_sync_clock_source(void)
{
    return (uint8_t)g_clock_source;
}

/** @brief Last octet of the server the next attempt would ask; 0 if there is nobody to ask. */
uint8_t udp_sync_server_host(void)
{
    sync_target_t target = sync_pick_target();
    uint8_t octets[4];

    memcpy(octets, &target.address, sizeof(octets));
    return octets[3];
}

/**
 * @brief The node's part in a change of the fleet's time.
 *
 * @return 0 it holds no step; 1 it leads and its flag is not up yet; 2 it leads, flag up;
 *         3 it follows and its flag is not up yet; 4 it follows, flag up; 5 it holds no step
 *         and its flag is up: it has noticed a step of the given server's time.
 */
uint8_t udp_sync_change_state(void)
{
    taskENTER_CRITICAL();
    uint8_t state = (g_notice == NOTICE_UP) ? 5U : 0U;
    if (g_change != CHANGE_NONE)
    {
        state = (g_change == CHANGE_LEADS) ? 1U : 3U;
        if (g_change_flag_epoch != CHANGE_NO_EPOCH)
        {
            state++;
        }
    }
    taskEXIT_CRITICAL();
    return state;
}

/** @brief The step the node holds, microseconds; 0 if it holds none. */
int64_t udp_sync_change_step_us(void)
{
    taskENTER_CRITICAL();
    int64_t step = (g_change != CHANGE_NONE) ? g_change_step_us : 0;
    taskEXIT_CRITICAL();
    return step;
}

/** @brief Steps of a change this node has added to its clock. */
uint32_t udp_sync_changes_done(void)
{
    return g_changes_done;
}

/** @brief Steps of a change this node has held and dropped. */
uint32_t udp_sync_changes_dropped(void)
{
    return g_changes_dropped;
}

/** @brief Requests this node's time server has answered. */
uint32_t udp_sync_requests_served(void)
{
    return g_requests_served;
}

/** @brief Requests left unanswered for want of an interrupt arrival stamp. */
uint32_t udp_sync_request_stamp_miss_count(void)
{
    return g_request_stamp_miss;
}

/** @brief Answered bursts since the server clock was last given up. */
uint32_t udp_sync_get_sync_count(void)
{
    return g_sync_count;
}

/** @brief Replies whose arrival the receive hook did not stamp. */
uint32_t udp_sync_hook_miss_count(void)
{
    return g_hook_miss_count;
}

/** @brief Duration of the last complete burst, microseconds. */
uint32_t udp_sync_last_burst_duration_us(void)
{
    return g_last_sync_duration_us;
}

/** @brief Smallest round trip of the last burst, microseconds. */
int32_t udp_sync_last_rtt_us(void)
{
    return g_last_rtt_us;
}

/** @brief Largest minus smallest round trip of the last burst, microseconds. */
int32_t udp_sync_last_rtt_margin_us(void)
{
    return g_last_rtt_margin_us;
}

/** @brief Answered exchanges of the last burst. */
int udp_sync_last_n(void)
{
    return g_last_n;
}

/** @brief Smallest round trip among the first five exchanges of the last burst, -1 if none. */
int32_t udp_sync_last_rtt5_us(void)
{
    return g_last_rtt5_us;
}

/** @brief Offset of the whole burst minus the offset its first five exchanges would have given. */
int32_t udp_sync_last_doff_us(void)
{
    return g_last_doff_us;
}

/**
 * @brief Format the arrival-stamp statistics for the 'rxs' line of the :9000 stream.
 *
 * isr/fb: frames with / without an interrupt stamp. all_*: age of the stamp over every
 * frame; syn_*: over matched sync replies. Count, sum, maximum, histogram
 * (<8 <16 <32 <64 <128 <256 <512 <1024 <4096 >=4096 us), cumulative since boot.
 *
 * @param buf destination.
 * @param len space left in buf.
 * @return characters written.
 */
int udp_sync_rx_stamp_format(char *buf, int len)
{
    if (len <= 0)
    {
        return 0;
    }
    int n = snprintf(buf, (size_t)len, " isr=%lu fb=%lu",
                     (unsigned long)g_rxs_isr, (unsigned long)g_rxs_fallback);
    const udp_sync_rxs_t *st[2] = {&g_rxs_all, &g_rxs_sync};
    const char *name[2] = {"all", "syn"};
    for (int k = 0; k < 2 && n < len; k++)
    {
        uint32_t cnt = st[k]->n;
        n += snprintf(buf + n, (size_t)(len - n), " %s_n=%lu %s_sum=%lu %s_max=%lu %s_h=",
                      name[k], (unsigned long)cnt,
                      name[k], (unsigned long)st[k]->sum_us,
                      name[k], (unsigned long)st[k]->max_us, name[k]);
        for (uint32_t i = 0U; i < UDP_SYNC_RXS_BINS && n < len; i++)
        {
            n += snprintf(buf + n, (size_t)(len - n), "%s%lu", (i == 0U) ? "" : "/",
                          (unsigned long)st[k]->bin[i]);
        }
    }
    return (n < len) ? n : (len - 1);
}
