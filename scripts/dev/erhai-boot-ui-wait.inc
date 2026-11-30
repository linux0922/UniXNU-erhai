#include <kern/task.h>
#include <kern/simple_lock.h>
#include <ipc/ipc_space.h>
#include <ipc/ipc_port.h>

struct proc;
extern task_t proc_task(struct proc *);
extern int proc_pid(struct proc *);
void erhai_s9_sample_ui_wait(struct proc *, const char *, char *, unsigned);
extern void ipc_mqueue_receive_continue(void *, wait_result_t);

/* Prefer a waiting worker outside the ordinary Mach receive path. */
void
erhai_s9_sample_ui_wait(struct proc *proc, const char *role, char *out, unsigned capacity)
{
    task_t task = proc_task(proc);
    if (!task || !task_lock_try(task)) {
        snprintf(out, capacity, "UI %s p%d task busy", role, proc_pid(proc));
        return;
    }
    if (queue_empty(&task->threads)) {
        task_unlock(task);
        snprintf(out, capacity, "UI %s p%d no thread", role, proc_pid(proc));
        return;
    }
    extern vm_offset_t vm_kernel_slide;
    unsigned index = 0, selected = 0, rank = 0, state = 0;
    uint64_t continuation = 0, pc = 0, lr = 0;
    int32_t trap = 0;
    mach_port_name_t destination = MACH_PORT_NULL;
    thread_t thread;
    queue_iterate(&task->threads, thread, thread_t, task_threads) {
        if (++index > 32) break;
        bool irq = ml_set_interrupts_enabled(false);
        if (!simple_lock_try(&thread->sched_lock, &thread_lck_grp)) {
            ml_set_interrupts_enabled(irq);
            continue;
        }
        const unsigned flags = thread->state;
        const uintptr_t resume = (uintptr_t)thread->continuation;
        unsigned candidate_rank = 1;
        if ((flags & TH_WAIT) && resume && resume != (uintptr_t)ipc_mqueue_receive_continue)
            candidate_rank = 3;
        else if ((flags & TH_RUN) && index > 1)
            candidate_rank = 2;
        if (candidate_rank > rank) {
            rank = candidate_rank;
            selected = index;
            state = flags;
            continuation = resume ? resume - vm_kernel_slide : 0;
            arm_saved_state_t *saved = thread->machine.upcb;
            pc = saved ? get_saved_state_pc(saved) : 0;
            lr = saved ? get_saved_state_lr(saved) : 0;
            trap = 0;
            destination = MACH_PORT_NULL;
            if (saved && is_saved_state64(saved)) {
                trap = (int32_t)get_saved_state_reg(saved, 16);
                if ((flags & TH_WAIT) && trap == -47 && (get_saved_state_reg(saved, 1) & MACH_SEND_MSG))
                    destination = (mach_port_name_t)get_saved_state_reg(saved, 3);
            }
        }
        thread_unlock(thread);
        ml_set_interrupts_enabled(irq);
        if (rank == 3) break;
    }
    ipc_space_t space = destination ? task->itk_space : IS_NULL;
    if (space) is_reference(space);
    task_unlock(task);
    if (!rank) {
        snprintf(out, capacity, "UI %s p%d threads busy", role, proc_pid(proc));
        return;
    }

    int peer = -1;
    if (space) {
        ipc_port_t port = IP_NULL;
        if (ipc_port_translate_send(space, destination, &port) == KERN_SUCCESS) {
            peer = ipc_port_get_receiver_task_locked(port, NULL);
            ip_mq_unlock(port);
        }
        is_release(space);
    }
    snprintf(out, capacity, "UI %s %u s%x x%d p%d C%llx U%llx L%llx",
        role, selected, state, trap, peer, (unsigned long long)continuation,
        (unsigned long long)pc, (unsigned long long)lr);
}
