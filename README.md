# AEGIS-QNX: Deterministic Microkernel Simplex Safety Shield for Physical AI

**AEGIS-QNX** solves the core barrier preventing foundation and neural policies from controlling safety-critical physical hardware: **AI inference is probabilistic and prone to latency spikes or out-of-distribution hallucinations, whereas physical actuators fail in milliseconds.**

Instead of running AI directly in the actuator path, AEGIS-QNX implements a **Simplex Safety Architecture** natively inside a **QNX SDP 8.0 Resource Manager** (`/dev/aegis_actuator`), decoupling untrusted low-priority AI inference from a `SCHED_FIFO` 1 kHz real-time safety arbiter.

---

## Architecture (QNX 8.0 Microkernel + Simplex Shield)

```mermaid
flowchart LR
    subgraph UserSpace["Low-Priority User Space (SCHED_OTHER)"]
        AI["AI Policy Engine<br/>(policy_engine.py)<br/>Adaptive MLP + Drift Detector"]
        SUP["Process Supervisor<br/>(supervisor.py)<br/>Auto-Respawn on SIGKILL"]
        FI["Fault Injector<br/>(fault_injector.py)"]
        SUP -. monitors/respawns .-> AI
    end

    subgraph QNX_ResMgr["High-Priority QNX Resource Manager (/dev/aegis_actuator)"]
        IPC["QNX IPC Handlers<br/>io_read / io_write / io_devctl<br/>(PTHREAD_PRIO_INHERIT)"]
        ARB["Simplex Safety Arbiter<br/>(1 kHz SCHED_FIFO Prio 60)<br/>ClockCycles() Profiler"]
        LQR["Verified LQR/PD<br/>Fallback Controller"]
        PLANT["2-DOF / Inverted Pendulum<br/>Actuator Plant"]

        IPC --> ARB
        LQR --> ARB
        ARB --> PLANT
    end

    AI -- "devctl(DCMD_AEGIS_STEP_AND_TELEM)" --> IPC
    FI -- "write(aegis_fault_cmd_t)" --> IPC
    IPC -- "read(aegis_telemetry_t)" --> HUD["20 Hz ANSI TUI & Web HUD"]