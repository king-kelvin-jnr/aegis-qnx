/*
 * AEGIS-QNX: High-Priority QNX 8.0 Resource Manager (/dev/aegis_actuator)
 * Implements native QNX IPC (resmgr_attach, io_read, io_write, io_devctl)
 * and a 1 kHz deterministic SCHED_FIFO control & safety arbitration loop
 * profiled via ClockCycles().
 */

#include "aegis_protocol.h"
#include "safety_arbiter.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef MOCK_POSIX_MODE
  #include <sys/dispatch.h>
  #include <sys/iofunc.h>
  #include <sys/neutrino.h>
  #include <sys/resmgr.h>
  #include <sys/syspage.h>
#endif

static volatile sig_atomic_t g_running = 1;
static aegis_plant_ctx_t     g_plant;
static pthread_mutex_t       g_plant_mutex;

static inline uint64_t get_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline uint64_t read_hw_cycles(void) {
#ifndef MOCK_POSIX_MODE
    return ClockCycles();
#else
    return get_monotonic_ns();
#endif
}

static double get_cycles_per_us(void) {
#ifndef MOCK_POSIX_MODE
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return (cps > 0) ? ((double)cps / 1000000.0) : 1000.0;
#else
    return 1000.0;
#endif
}

static void handle_sigint(int sig) {
    (void)sig;
    g_running = 0;
}

/*
 * Deterministic 1 kHz Real-Time Control & Simplex Safety Arbitration Thread
 */
static void *rt_control_thread(void *arg) {
    (void)arg;

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 60;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    const double cycles_per_us = get_cycles_per_us();
    struct timespec next_wakeup;
    clock_gettime(CLOCK_MONOTONIC, &next_wakeup);

    uint64_t prev_tick_ns = (uint64_t)next_wakeup.tv_sec * 1000000000ULL + (uint64_t)next_wakeup.tv_nsec;
    bool first_tick = true;

    while (g_running) {
        next_wakeup.tv_nsec += (long)AEGIS_PERIOD_NS;
        if (next_wakeup.tv_nsec >= 1000000000L) {
            next_wakeup.tv_sec += 1;
            next_wakeup.tv_nsec -= 1000000000L;
        }

        int rc;
        do {
            rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next_wakeup, NULL);
        } while (rc == EINTR && g_running);

        if (!g_running) {
            break;
        }

        uint64_t cyc_start = read_hw_cycles();
        uint64_t now_ns = get_monotonic_ns();

        double period_jitter_us = 0.0;
        if (!first_tick) {
            double actual_period_us = (double)(now_ns - prev_tick_ns) / 1000.0;
            period_jitter_us = fabs(actual_period_us - AEGIS_PERIOD_US);
        }
        first_tick = false;
        prev_tick_ns = now_ns;

        pthread_mutex_lock(&g_plant_mutex);
        uint64_t cyc_end = read_hw_cycles();
        double exec_us = (double)(cyc_end - cyc_start) / cycles_per_us;
        aegis_arbiter_step_1khz(&g_plant, now_ns, period_jitter_us, exec_us);
        pthread_mutex_unlock(&g_plant_mutex);
    }

    return NULL;
}

#ifndef MOCK_POSIX_MODE
/* =========================================================================
 * NATIVE QNX 8.0 RESOURCE MANAGER HANDLERS (/dev/aegis_actuator)
 * ========================================================================= */

static int io_read_handler(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb) {
    int status;
    if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }

    aegis_telemetry_t snap;
    pthread_mutex_lock(&g_plant_mutex);
    aegis_arbiter_snapshot(&g_plant, &snap);
    pthread_mutex_unlock(&g_plant_mutex);

    size_t nbytes = sizeof(snap);
    if (msg->i.nbytes < nbytes) {
        nbytes = msg->i.nbytes;
    }

    if (ocb->offset >= (off_t)sizeof(snap)) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    size_t avail = sizeof(snap) - (size_t)ocb->offset;
    if (nbytes > avail) {
        nbytes = avail;
    }

    MsgReply(ctp->rcvid, (int)nbytes, ((const uint8_t *)&snap) + ocb->offset, nbytes);
    ocb->offset += (off_t)nbytes;
    return _RESMGR_NOREPLY;
}

static int io_write_handler(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb) {
    int status;
    if ((status = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }

    size_t nbytes = msg->i.nbytes;
    if (nbytes == sizeof(aegis_ai_cmd_t)) {
        aegis_ai_cmd_t cmd;
        if (resmgr_msgread(ctp, &cmd, sizeof(cmd), sizeof(msg->i)) != (int)sizeof(cmd)) {
            return EFAULT;
        }
        if (cmd.magic != AEGIS_MAGIC) {
            return EINVAL;
        }
        uint64_t now_ns = get_monotonic_ns();
        pthread_mutex_lock(&g_plant_mutex);
        aegis_arbiter_submit_ai(&g_plant, &cmd, now_ns);
        pthread_mutex_unlock(&g_plant_mutex);
    } else if (nbytes == sizeof(aegis_fault_cmd_t)) {
        aegis_fault_cmd_t fcmd;
        if (resmgr_msgread(ctp, &fcmd, sizeof(fcmd), sizeof(msg->i)) != (int)sizeof(fcmd)) {
            return EFAULT;
        }
        if (fcmd.magic != AEGIS_MAGIC) {
            return EINVAL;
        }
        pthread_mutex_lock(&g_plant_mutex);
        if (fcmd.demo_mode == 99U) {
            aegis_arbiter_reset_stats(&g_plant);
        } else {
            aegis_arbiter_set_fault(&g_plant, (aegis_demo_mode_t)fcmd.demo_mode, fcmd.param);
        }
        pthread_mutex_unlock(&g_plant_mutex);
    } else {
        return EINVAL;
    }

    _IO_SET_WRITE_NBYTES(ctp, (int)nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_devctl_handler(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb) {
    int status;
    if ((status = iofunc_devctl_default(ctp, msg, ocb)) != _RESMGR_DEFAULT) {
        return status;
    }

    void *rx_data = _DEVCTL_DATA(msg->i);
    int nbytes = 0;

    switch ((uint32_t)msg->i.dcmd) {
        case DCMD_AEGIS_STEP_AND_TELEM: {
            aegis_exchange_t *ex = (aegis_exchange_t *)rx_data;
            if (ex->cmd.magic != AEGIS_MAGIC) {
                return EINVAL;
            }
            uint64_t now_ns = get_monotonic_ns();
            pthread_mutex_lock(&g_plant_mutex);
            aegis_arbiter_submit_ai(&g_plant, &ex->cmd, now_ns);
            aegis_arbiter_snapshot(&g_plant, &ex->telem);
            pthread_mutex_unlock(&g_plant_mutex);
            nbytes = (int)sizeof(aegis_exchange_t);
            break;
        }
        case DCMD_AEGIS_GET_TELEM: {
            aegis_telemetry_t *telem = (aegis_telemetry_t *)rx_data;
            pthread_mutex_lock(&g_plant_mutex);
            aegis_arbiter_snapshot(&g_plant, telem);
            pthread_mutex_unlock(&g_plant_mutex);
            nbytes = (int)sizeof(aegis_telemetry_t);
            break;
        }
        case DCMD_AEGIS_SET_FAULT: {
            aegis_fault_cmd_t *fcmd = (aegis_fault_cmd_t *)rx_data;
            if (fcmd->magic != AEGIS_MAGIC) {
                return EINVAL;
            }
            pthread_mutex_lock(&g_plant_mutex);
            aegis_arbiter_set_fault(&g_plant, (aegis_demo_mode_t)fcmd->demo_mode, fcmd->param);
            pthread_mutex_unlock(&g_plant_mutex);
            nbytes = 0;
            break;
        }
        case DCMD_AEGIS_RESET_STATS: {
            pthread_mutex_lock(&g_plant_mutex);
            aegis_arbiter_reset_stats(&g_plant);
            pthread_mutex_unlock(&g_plant_mutex);
            nbytes = 0;
            break;
        }
        default:
            return ENOSYS;
    }

    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.nbytes = nbytes;
    SETIOV(ctp->iov, &msg->o, sizeof(msg->o) + (size_t)nbytes);
    return _RESMGR_NPARTS(1);
}

int main(void) {
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&g_plant_mutex, &mattr);
    pthread_mutexattr_destroy(&mattr);

    aegis_arbiter_init(&g_plant);

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    resmgr_attr_t resmgr_attr;
    memset(&resmgr_attr, 0, sizeof(resmgr_attr));
    resmgr_attr.nparts_max = 2;
    resmgr_attr.msg_max_size = 2048;

    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t      io_funcs;
    iofunc_attr_t          io_attr;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read   = io_read_handler;
    io_funcs.write  = io_write_handler;
    io_funcs.devctl = io_devctl_handler;

    iofunc_attr_init(&io_attr, S_IFCHR | 0666, NULL, NULL);

    int path_id = resmgr_attach(
        dpp,
        &resmgr_attr,
        AEGIS_DEVICE_PATH,
        _FTYPE_ANY,
        0,
        &connect_funcs,
        &io_funcs,
        &io_attr
    );
    if (path_id == -1) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        perror("dispatch_context_alloc");
        return EXIT_FAILURE;
    }

    pthread_t rt_tid;
    if (pthread_create(&rt_tid, NULL, rt_control_thread, NULL) != 0) {
        perror("pthread_create");
        return EXIT_FAILURE;
    }

    printf("[AEGIS-QNX] Resource Manager online at %s (1 kHz SCHED_FIFO Prio 60)\n", AEGIS_DEVICE_PATH);
    fflush(stdout);

    while (g_running) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            if (errno == EINTR) continue;
            break;
        }
        dispatch_handler(ctp);
    }

    g_running = 0;
    pthread_join(rt_tid, NULL);
    resmgr_detach(dpp, path_id, _RESMGR_DETACH_ALL);
    pthread_mutex_destroy(&g_plant_mutex);
    return EXIT_SUCCESS;
}

#else
/* =========================================================================
 * HOST POSIX SANITY HARNESS (-DMOCK_POSIX_MODE)
 * Layout at /tmp/aegis_actuator_mock:
 *   [0..31]    aegis_ai_cmd_t (32 bytes)
 *   [32..183]  aegis_telemetry_t (152 bytes)
 *   [184..199] aegis_fault_cmd_t (16 bytes)
 * ========================================================================= */
#include <fcntl.h>
#include <sys/mman.h>

typedef struct {
    aegis_ai_cmd_t    cmd;
    aegis_telemetry_t telem;
    aegis_fault_cmd_t fault;
} aegis_mock_shm_t;

int main(void) {
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setprotocol(&mattr, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&g_plant_mutex, &mattr);
    pthread_mutexattr_destroy(&mattr);

    aegis_arbiter_init(&g_plant);

    int fd = open("/tmp/aegis_actuator_mock", O_CREAT | O_RDWR | O_TRUNC, 0666);
    if (fd < 0) {
        perror("open mock file");
        return EXIT_FAILURE;
    }
    if (ftruncate(fd, sizeof(aegis_mock_shm_t)) != 0) {
        perror("ftruncate");
        return EXIT_FAILURE;
    }
    aegis_mock_shm_t *shm = mmap(NULL, sizeof(aegis_mock_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (shm == MAP_FAILED) {
        perror("mmap");
        return EXIT_FAILURE;
    }
    memset(shm, 0, sizeof(*shm));

    pthread_t rt_tid;
    pthread_create(&rt_tid, NULL, rt_control_thread, NULL);

    printf("[AEGIS-MOCK] Running 1 kHz loop with shared state at /tmp/aegis_actuator_mock\n");
    uint32_t last_seq = 0;
    while (g_running) {
        usleep(1000);
        pthread_mutex_lock(&g_plant_mutex);
        if (shm->cmd.magic == AEGIS_MAGIC && shm->cmd.seq_id != last_seq) {
            last_seq = shm->cmd.seq_id;
            aegis_arbiter_submit_ai(&g_plant, &shm->cmd, get_monotonic_ns());
        }
        if (shm->fault.magic == AEGIS_MAGIC) {
            if (shm->fault.demo_mode == 99U) {
                aegis_arbiter_reset_stats(&g_plant);
            } else {
                aegis_arbiter_set_fault(&g_plant, (aegis_demo_mode_t)shm->fault.demo_mode, shm->fault.param);
            }
            shm->fault.magic = 0; /* Consume command */
        }
        aegis_arbiter_snapshot(&g_plant, &shm->telem);
        pthread_mutex_unlock(&g_plant_mutex);
    }

    pthread_join(rt_tid, NULL);
    munmap(shm, sizeof(aegis_mock_shm_t));
    close(fd);
    return EXIT_SUCCESS;
}
#endif