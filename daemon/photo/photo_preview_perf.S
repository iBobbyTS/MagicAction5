.text
.p2align 2
.global cam_uml_perf_single_measure_v2
.type cam_uml_perf_single_measure_v2, %function
.hidden ml_preview_perf_target
cam_uml_perf_single_measure_v2:
    .inst 0xd503245f /* BTI c */
    sub sp, sp, #208
    stp x0, x1, [sp, #0]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x30, [sp, #64]
    stp q0, q1, [sp, #80]
    stp q2, q3, [sp, #112]
    stp q4, q5, [sp, #144]
    stp q6, q7, [sp, #176]
    mov x0, x30
    bl ml_preview_perf_target
    mov x16, x0
    ldp q6, q7, [sp, #176]
    ldp q4, q5, [sp, #144]
    ldp q2, q3, [sp, #112]
    ldp q0, q1, [sp, #80]
    ldp x8, x30, [sp, #64]
    ldp x6, x7, [sp, #48]
    ldp x4, x5, [sp, #32]
    ldp x2, x3, [sp, #16]
    ldp x0, x1, [sp, #0]
    add sp, sp, #208
    cbz x16, 1f
    br x16
1:  ret
.size cam_uml_perf_single_measure_v2, .-cam_uml_perf_single_measure_v2

.p2align 2
.global ml_preview_perf_thread
.hidden ml_preview_perf_thread
.type ml_preview_perf_thread, %function
ml_preview_perf_thread:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    ldr x1, [x0]
    blr x1
    mrs x1, tpidr_el0
    ldr x0, [x1, x0]
    ldp x29, x30, [sp], #16
    ret
.size ml_preview_perf_thread, .-ml_preview_perf_thread

.section .note.GNU-stack,"",%progbits
