// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal host-side ChibiOS buffers-queue perimeter for the Phase 10.1 USB
// report metadata native harness. Production usb_driver.c uses the queue
// object fields, callback linking and these API calls; the harness stores a
// small fixed report queue so transmit-completion and flush paths run.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ch.h"

#define HAL_BUFFERS_TEST_SLOTS 4
#define HAL_BUFFERS_TEST_BYTES 64

typedef struct io_buffers_queue io_buffers_queue_t;
typedef void (*bqnotify_t)(io_buffers_queue_t *bqp);

struct io_buffers_queue {
    bool           suspended;
    uint8_t       *bwrptr;
    uint8_t       *brdptr;
    uint8_t       *btop;
    size_t         bsize;
    size_t         bn;
    uint8_t       *buffers;
    uint8_t       *ptr;
    uint8_t       *top;
    bqnotify_t     notify;
    void          *link;
    size_t         head;
    size_t         count;
    uint8_t        slot_data[HAL_BUFFERS_TEST_SLOTS][HAL_BUFFERS_TEST_BYTES];
    size_t         slot_len[HAL_BUFFERS_TEST_SLOTS];
};

typedef io_buffers_queue_t input_buffers_queue_t;
typedef io_buffers_queue_t output_buffers_queue_t;

#define BQ_BUFFER_SIZE(n, size) (((size_t)(size) + sizeof(size_t)) * (size_t)(n))
#define bqGetLinkX(bqp)         ((bqp)->link)
#define obqIsEmptyI(obqp)       ((obqp)->count == 0U)
#define ibqIsEmptyI(ibqp)       ((ibqp)->count == 0U)

void     ibqObjectInit(input_buffers_queue_t *ibqp, bool suspended, uint8_t *bp, size_t size, size_t n, bqnotify_t infy, void *link);
void     ibqResetI(input_buffers_queue_t *ibqp);
uint8_t *ibqGetEmptyBufferI(input_buffers_queue_t *ibqp);
void     ibqPostFullBufferI(input_buffers_queue_t *ibqp, size_t size);
size_t   ibqReadTimeout(input_buffers_queue_t *ibqp, uint8_t *bp, size_t n, sysinterval_t timeout);

void     obqObjectInit(output_buffers_queue_t *obqp, bool suspended, uint8_t *bp, size_t size, size_t n, bqnotify_t onfy, void *link);
void     obqResetI(output_buffers_queue_t *obqp);
uint8_t *obqGetFullBufferI(output_buffers_queue_t *obqp, size_t *sizep);
void     obqReleaseEmptyBufferI(output_buffers_queue_t *obqp);
msg_t    obqGetEmptyBufferTimeoutS(output_buffers_queue_t *obqp, sysinterval_t timeout);
void     obqPostFullBufferS(output_buffers_queue_t *obqp, size_t size);
size_t   obqWriteTimeout(output_buffers_queue_t *obqp, const uint8_t *bp, size_t n, sysinterval_t timeout);
msg_t    obqPutTimeout(output_buffers_queue_t *obqp, uint8_t b, sysinterval_t timeout);
void     obqFlush(output_buffers_queue_t *obqp);
void     bqSuspendI(output_buffers_queue_t *obqp);
void     bqResumeX(output_buffers_queue_t *obqp);
