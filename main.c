include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/kvm.h>

/* * THE GUEST PAYLOAD (16-bit Real Mode x86 Machine Code)
 * Equivalent assembly:
 * mov al, 0x42      ; Put the hex value 0x42 (ASCII 'B') into register AL
 * out 0x10, al      ; Send the byte in AL out to I/O port 0x10
 * hlt               ; Halt the processor
 */
const uint8_t guest_code[] = {
    0xB0, 0x42,         
    0xE6, 0x10,         
    0xF4                
};

int main() {
    // 1. OPEN THE KVM SYSTEM DEVICE
    int kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0) {
        perror("Failed to open /dev/kvm (Is virtualization enabled in your BIOS?)");
        return 1;
    }

    // 2. CREATE THE VIRTUAL MACHINE
    int vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
    if (vm_fd < 0) {
        perror("Failed to create VM");
        return 1;
    }

    // 3. ALLOCATE HOST RAM FOR THE GUEST
    size_t mem_size = 0x1000; // 4096 bytes (1 Standard Page)
    void *guest_memory = mmap(NULL, mem_size, PROT_READ | PROT_WRITE, 
                              MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (guest_memory == MAP_FAILED) {
        perror("Failed to allocate guest memory");
        return 1;
    }

    // Drop our assembled machine code directly into the guest's memory at offset 0
    memcpy(guest_memory, guest_code, sizeof(guest_code));

    // 4. REGISTER THE MEMORY WITH KVM
    struct kvm_userspace_memory_region region = {
        .slot = 0,
        .guest_phys_addr = 0x0000,
        .memory_size = mem_size,
        .userspace_addr = (uint64_t)guest_memory
    };

    if (ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0) {
        perror("Failed to set user memory region");
        return 1;
    }

    // 5. CREATE THE VIRTUAL CPU (vCPU ID: 0)
    int vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);
    if (vcpu_fd < 0) {
        perror("Failed to create vCPU");
        return 1;
    }

    // 6. MAP THE SHARED "RUN" STRUCT
    int mmap_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, NULL);
    struct kvm_run *run = mmap(NULL, mmap_size, PROT_READ | PROT_WRITE, 
                               MAP_SHARED, vcpu_fd, 0);

    // 7. CONFIGURE THE CPU'S STARTING STATE
    struct kvm_sregs sregs;
    ioctl(vcpu_fd, KVM_GET_SREGS, &sregs);
    sregs.cs.base = 0;       // Override real-mode BIOS boot defaults
    sregs.cs.selector = 0;
    ioctl(vcpu_fd, KVM_SET_SREGS, &sregs);

    struct kvm_regs regs;
    ioctl(vcpu_fd, KVM_GET_REGS, &regs);
    regs.rip = 0x0000;       // Tell the CPU to start reading instructions at address 0
    regs.rflags = 0x2;       // Standard x86 architectural requirement (Bit 1 must be set)
    ioctl(vcpu_fd, KVM_SET_REGS, &regs);

    // 8. THE EXECUTION LOOP
    printf("Hypervisor initialized. Firing up guest vCPU...\n\n");

    while (1) {
        // HAND OVER CONTROL TO THE GUEST (This call blocks until the guest pauses)
        if (ioctl(vcpu_fd, KVM_RUN, NULL) < 0) {
            perror("KVM_RUN failed");
            return 1;
        }

        switch (run->exit_reason) {
            case KVM_EXIT_IO:
                if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == 0x10) {
                    uint8_t *data_ptr = (uint8_t *)run + run->io.data_offset;
                    printf("[HOST TRAP] Guest yelled out to port 0x10: 0x%02X (ASCII: '%c')\n", 
                           *data_ptr, *data_ptr);
                }
                break;

            case KVM_EXIT_HLT:
                printf("\n[HOST TRAP] Guest executed 'HLT'. Processor asleep. Exiting cleanly.\n");
                goto cleanup;

            case KVM_EXIT_FAIL_ENTRY:
                fprintf(stderr, "Fatal: CPU rejected the initial register state.\n");
                goto cleanup;

            default:
                printf("Guest exited for an unhandled reason: %d\n", run->exit_reason);
                goto cleanup;
        }
    }

cleanup:
    munmap(run, mmap_size);
    munmap(guest_memory, mem_size);
    close(vcpu_fd);
    close(vm_fd);
    close(kvm_fd);
    return 0;
}
