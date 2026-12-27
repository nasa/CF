/************************************************************************
 * NASA Docket No. GSC-18,447-1, and identified as “CFS CFDP (CF)
 * Application version 3.0.0”
 *
 * Copyright (c) 2019 United States Government as represented by the
 * Administrator of the National Aeronautics and Space Administration.
 * All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you may
 * not use this file except in compliance with the License. You may obtain
 * a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 ************************************************************************/

/**
 * @file
 *
 *  The CF Application main CFDP engine and PDU parsing implementation
 *
 *  This file contains two sets of functions. The first is what is needed
 *  to deal with CFDP PDUs. Specifically validating them for correctness
 *  and ensuring the byte-order is correct for the target. The second
 *  is incoming and outgoing CFDP PDUs pass through here. All receive
 *  CFDP PDU logic is performed here and the data is passed to the
 *  R (rx) and S (tx) logic.
 */

#include "cfe.h"
#include "cf_verify.h"
#include "cf_app.h"
#include "cf_eventids.h"
#include "cf_perfids.h"
#include "cf_cfdp.h"
#include "cf_utils.h"

#include "cf_cfdp_r.h"
#include "cf_cfdp_s.h"
#include "cf_cfdp_dispatch.h"
#include "cf_cfdp_sbintf.h"

#include <string.h>
#include "cf_assert.h"

/**
 * State data for engine init
 *
 * Tracks the next engine pointers to use
 */
typedef struct CF_EngineInitState
{
    CF_History_t      *history;
    CF_Transaction_t  *txn;
    CF_ChunkWrapper_t *cw;
    size_t             chunk_mem_offset;
} CF_EngineInitState_t;

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_EncodeStart(CF_EncoderState_t      *penc,
                         void                   *msgbuf,
                         CF_Logical_PduBuffer_t *ph,
                         size_t                  encap_hdr_size,
                         size_t                  total_size)
{
    /* Clear the PDU buffer structure to start */
    memset(ph, 0, sizeof(*ph));

    /* attach encoder object to PDU buffer which is attached to SB (encapsulation) buffer */
    penc->base = (uint8 *)msgbuf;
    ph->penc   = penc;

    CF_CFDP_CodecReset(&penc->codec_state, total_size);

    /*
     * adjust so that the base points to the actual PDU Header, this makes the offset
     * refer to the real offset within the CFDP PDU, rather than the offset of the SB
     * msg container.
     */
    if (total_size > encap_hdr_size)
    {
        penc->codec_state.max_size -= encap_hdr_size;
        penc->base                 += encap_hdr_size;
    }
    else
    {
        CF_CFDP_CodecSetDone(&penc->codec_state);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_DecodeStart(CF_DecoderState_t      *pdec,
                         const void             *msgbuf,
                         CF_Logical_PduBuffer_t *ph,
                         size_t                  encap_hdr_size,
                         size_t                  total_size)
{
    /* Clear the PDU buffer structure to start */
    memset(ph, 0, sizeof(*ph));

    /* attach decoder object to PDU buffer which is attached to SB (encapsulation) buffer */
    pdec->base = (const uint8 *)msgbuf;
    ph->pdec   = pdec;

    CF_CFDP_CodecReset(&pdec->codec_state, total_size);

    /*
     * adjust so that the base points to the actual PDU Header, this makes the offset
     * refer to the real offset within the CFDP PDU, rather than the offset of the SB
     * msg container.
     */
    if (total_size > encap_hdr_size)
    {
        pdec->codec_state.max_size -= encap_hdr_size;
        pdec->base                 += encap_hdr_size;
    }
    else
    {
        CF_CFDP_CodecSetDone(&pdec->codec_state);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_ArmAckTimer(CF_Transaction_t *txn)
{
    const CF_Channel_t *chan = CF_GetChannelFromTxn(txn);
    CF_Timer_InitRelSec(&txn->ack_timer, chan->config.ack_timer_s);
    txn->flags.com.ack_timer_armed = true;
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static inline CF_CFDP_Class_t CF_CFDP_GetClass(const CF_Transaction_t *txn)
{
    CF_Assert(txn->flags.com.q_index != CF_QueueIdx_FREE);
    return !!((txn->state == CF_TxnState_S2) || (txn->state == CF_TxnState_R2));
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static inline bool CF_CFDP_IsSender(CF_Transaction_t *txn)
{
    CF_Assert(txn->history);

    return (txn->history->dir == CF_Direction_TX);
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_ArmInactTimer(CF_Transaction_t *txn)
{
    const CF_Channel_t *chan = CF_GetChannelFromTxn(txn);
    CF_Timer_Seconds_t  Sec;

    /* select timeout based on the state */
    if (CF_CFDP_GetAckTxnStatus(txn) == CF_CFDP_AckTxnStatus_ACTIVE)
    {
        /* in an active transaction, we expect traffic so use the normal inactivity timer */
        Sec = chan->config.inactivity_timer_s;
    }
    else
    {
        /* in an inactive transaction, we do NOT expect traffic, and this timer is now used
         * just in case any late straggler PDUs dp get delivered.  In this case the
         * time should be longer than the retransmit time (ack timer) but less than the full
         * inactivity timer (because again, we are not expecting traffic, so waiting the full
         * timeout would hold resources longer than needed).  Using double the ack timer should
         * ensure that if the remote retransmitted anything, we will see it, and avoids adding
         * another config option just for this. */
        Sec = chan->config.ack_timer_s * 2;
    }

    CF_Timer_InitRelSec(&txn->inactivity_timer, Sec);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp_r.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
bool CF_CFDP_CheckAckNakCount(CF_Transaction_t *txn, uint8 *counter)
{
    CF_Channel_t *chan = CF_GetChannelFromTxn(txn);
    bool          is_ok;
    uint16        Event;

    /* Check limit and handle if needed */
    is_ok = (*counter < chan->config.ack_limit);

    if (is_ok)
    {
        /* Under limit, Increment acknak counter */
        ++(*counter);
    }
    else
    {
        /* Reached limit */
        ++chan->stat.counters.fault.ack_limit;

        if (txn->history->dir == CF_Direction_TX)
        {
            Event = CF_CFDP_S_ACK_LIMIT_ERR_EID;
        }
        else
        {
            Event = CF_CFDP_R_ACK_LIMIT_ERR_EID;
        }

        CFE_EVS_SendEvent(Event,
                          CFE_EVS_EventType_ERROR,
                          "CF(%lu:%lu): ACK/NAK limit reached",
                          (unsigned long)txn->history->peer_eid,
                          (unsigned long)txn->history->seq_num);
    }

    return is_ok;
}
/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_DispatchRecv(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    static const CF_CFDP_TxnRecvDispatchTable_t state_fns = {
        .rx = { [CF_TxnState_INIT] = CF_CFDP_RecvInit,
               [CF_TxnState_R1]   = CF_CFDP_R1_Recv,
               [CF_TxnState_S1]   = CF_CFDP_S1_Recv,
               [CF_TxnState_R2]   = CF_CFDP_R2_Recv,
               [CF_TxnState_S2]   = CF_CFDP_S2_Recv,
               [CF_TxnState_DROP] = CF_CFDP_RecvDrop,
               [CF_TxnState_HOLD] = CF_CFDP_RecvHold }
    };

    CF_CFDP_RxStateDispatch(txn, ph, &state_fns);
    CF_CFDP_ArmInactTimer(txn); /* whenever a packet was received by the other size, always arm its inactivity timer */
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static CF_ChunkWrapper_t *CF_CFDP_FindUnusedChunks(CF_Channel_t *chan, CF_Direction_t dir)
{
    CF_ChunkWrapper_t *ret;
    CF_CListNode_t   **chunklist_head;

    chunklist_head = CF_GetChunkListHead(chan, dir);

    /* this should never be null */
    CF_Assert(chunklist_head);

    if (*chunklist_head == NULL)
    {
        ret = NULL;
    }
    else
    {
        ret = container_of(CF_CList_Pop(chunklist_head), CF_ChunkWrapper_t, cl_node);
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static void CF_CFDP_SetPduLength(CF_Logical_PduBuffer_t *ph)
{
    uint16 final_pos;

    /* final position of the encoder state should reflect the entire PDU length */
    final_pos = CF_CODEC_GET_POSITION(ph->penc);

    if (final_pos >= ph->pdu_header.header_encoded_length)
    {
        /* the value that goes into the packet is length _after_ header */
        ph->pdu_header.data_encoded_length = final_pos - ph->pdu_header.header_encoded_length;
    }

    CF_CFDP_EncodeHeaderFinalSize(ph->penc, &ph->pdu_header);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CF_Logical_PduBuffer_t *CF_CFDP_ConstructPduHeader(const CF_Transaction_t *txn,
                                                   CF_CFDP_FileDirective_t directive_code,
                                                   CF_EntityId_t           src_eid,
                                                   CF_EntityId_t           dst_eid,
                                                   bool                    towards_sender,
                                                   CF_TransactionSeq_t     tsn,
                                                   bool                    silent)
{
    /* directive_code == 0 if file data */
    CF_Logical_PduBuffer_t *ph;
    CF_Logical_PduHeader_t *hdr;
    uint8                   eid_len;

    ph = CF_CFDP_MsgOutGet(txn, silent);

    if (ph)
    {
        hdr = &ph->pdu_header;

        hdr->version   = 1;
        hdr->pdu_type  = (directive_code == 0);     /* set to '1' for file data PDU, '0' for a directive PDU */
        hdr->direction = (towards_sender != false); /* set to '1' for toward sender, '0' for toward receiver */
        hdr->txm_mode  = (CF_CFDP_GetClass(txn) == CF_CFDP_Class_1); /* set to '1' for class 1 data, '0' for class 2 */

        /* choose the larger of the two EIDs to determine size */
        if (src_eid > dst_eid)
        {
            eid_len = CF_CFDP_GetValueEncodedSize(src_eid);
        }
        else
        {
            eid_len = CF_CFDP_GetValueEncodedSize(dst_eid);
        }

        /*
         * This struct holds the "real" length - when assembled into the final packet
         * this is encoded as 1 less than this value
         */
        hdr->eid_length     = eid_len;
        hdr->txn_seq_length = CF_CFDP_GetValueEncodedSize(tsn);

        hdr->source_eid      = src_eid;
        hdr->destination_eid = dst_eid;
        hdr->sequence_num    = tsn;

        /*
         * encode the known parts so far.  total_size field cannot be
         * included yet because its value is not known, but the basic
         * encoding of the other stuff needs to be done so the position
         * of any data fields can be determined.
         */
        CF_CFDP_EncodeHeaderWithoutSize(ph->penc, hdr);

        /* If directive code is zero, the PDU is a file data PDU which has no directive code field.
         * So only set if non-zero, otherwise it will write a 0 to a byte in a file data PDU where we
         * don't necessarily want a 0. */
        if (directive_code)
        {
            /* set values which can be determined at this time */
            ph->fdirective.directive_code = directive_code;

            CF_CFDP_EncodeFileDirectiveHeader(ph->penc, &ph->fdirective);
        }
    }

    return ph;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_SendMd(CF_Transaction_t *txn)
{
    CF_Engine_t            *engine_ptr = CF_GetEngine();
    CF_Logical_PduBuffer_t *ph         = CF_CFDP_ConstructPduHeader(txn,
                                                            CF_CFDP_FileDirective_METADATA,
                                                            engine_ptr->config.local_eid,
                                                            txn->history->peer_eid,
                                                            0,
                                                            txn->history->seq_num,
                                                            0);
    CF_Logical_PduMd_t     *md;
    CFE_Status_t            sret = CFE_SUCCESS;

    if (!ph)
    {
        sret = CF_SEND_PDU_NO_BUF_AVAIL_ERROR;
    }
    else
    {
        md = &ph->int_header.md;

        CF_Assert((txn->state == CF_TxnState_S1) || (txn->state == CF_TxnState_S2));

        md->size      = txn->fsize;
        md->close_req = txn->flags.com.close_req;

        /* at this point, need to append filenames into md packet */
        /* this does not actually copy here - that is done during encode */
        md->source_filename.length =
            OS_strnlen(txn->history->fnames.src_filename, sizeof(txn->history->fnames.src_filename));
        md->source_filename.data_ptr = txn->history->fnames.src_filename;
        md->dest_filename.length =
            OS_strnlen(txn->history->fnames.dst_filename, sizeof(txn->history->fnames.dst_filename));
        md->dest_filename.data_ptr = txn->history->fnames.dst_filename;

        CF_CFDP_EncodeMd(ph->penc, md);
        CF_CFDP_SetPduLength(ph);
        CF_CFDP_Send(CF_GetChannelFromTxn(txn), ph);

        CF_TRACE("%s(): Sent MD, size=%lu, cr=%d, ct=%d\n",
                 __func__,
                 (unsigned long)md->size,
                 (int)md->close_req,
                 (int)md->checksum_type);
    }

    return sret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_SendFd(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    /* NOTE: SendFd does not need a call to CF_CFDP_MsgOutGet, as the caller already has it */
    CFE_Status_t ret = CFE_SUCCESS;

    /* this should check if any encoding error occurred */

    /* update PDU length */
    CF_CFDP_SetPduLength(ph);
    CF_CFDP_Send(CF_GetChannelFromTxn(txn), ph);

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_AppendTlv(CF_Logical_TlvList_t *ptlv_list, CF_CFDP_TlvType_t tlv_type)
{
    CF_Logical_Tlv_t *ptlv;
    CF_Engine_t      *engine_ptr = CF_GetEngine();

    if (ptlv_list->num_tlv < CF_PDU_MAX_TLV)
    {
        ptlv = &ptlv_list->tlv[ptlv_list->num_tlv];
        ++ptlv_list->num_tlv;
    }
    else
    {
        ptlv = NULL;
    }

    if (ptlv)
    {
        ptlv->type = tlv_type;

        if (tlv_type == CF_CFDP_TLV_TYPE_ENTITY_ID)
        {
            ptlv->data.eid = engine_ptr->config.local_eid;
            ptlv->length   = CF_CFDP_GetValueEncodedSize(ptlv->data.eid);
        }
        else
        {
            ptlv->data.data_ptr = NULL;
            ptlv->length        = 0;
        }
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_SendEof(CF_Transaction_t *txn)
{
    CF_Engine_t            *engine_ptr = CF_GetEngine();
    CF_Logical_PduBuffer_t *ph         = CF_CFDP_ConstructPduHeader(txn,
                                                            CF_CFDP_FileDirective_EOF,
                                                            engine_ptr->config.local_eid,
                                                            txn->history->peer_eid,
                                                            0,
                                                            txn->history->seq_num,
                                                            0);
    CF_Logical_PduEof_t    *eof;
    CFE_Status_t            ret = CFE_SUCCESS;

    if (!ph)
    {
        ret = CF_SEND_PDU_NO_BUF_AVAIL_ERROR;
    }
    else
    {
        eof = &ph->int_header.eof;

        eof->cc   = CF_TxnStatus_To_ConditionCode(txn->history->txn_stat);
        eof->crc  = txn->crc.result;
        eof->size = txn->fsize;

        if (eof->cc != CF_CFDP_ConditionCode_NO_ERROR)
        {
            CF_CFDP_AppendTlv(&eof->tlv_list, CF_CFDP_TLV_TYPE_ENTITY_ID);
        }

        CF_CFDP_EncodeEof(ph->penc, eof);
        CF_CFDP_SetPduLength(ph);
        CF_CFDP_Send(CF_GetChannelFromTxn(txn), ph);

        CF_TRACE("%s(): Sent EOF, cc=%d, crc=%08lx, size=%lu\n",
                 __func__,
                 (int)eof->cc,
                 (unsigned long)eof->crc,
                 (unsigned long)eof->size);
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_SendAck(CF_Transaction_t *txn, CF_CFDP_FileDirective_t dir_code)
{
    CF_Logical_PduBuffer_t *ph;
    CF_Logical_PduAck_t    *ack;
    CFE_Status_t            ret        = CFE_SUCCESS;
    CF_Engine_t            *engine_ptr = CF_GetEngine();

    CF_Assert((dir_code == CF_CFDP_FileDirective_EOF) || (dir_code == CF_CFDP_FileDirective_FIN));

    if (CF_CFDP_IsSender(txn))
    {
        ph = CF_CFDP_ConstructPduHeader(txn,
                                        CF_CFDP_FileDirective_ACK,
                                        engine_ptr->config.local_eid,
                                        txn->history->peer_eid,
                                        false,
                                        txn->history->seq_num,
                                        0);
    }
    else
    {
        ph = CF_CFDP_ConstructPduHeader(txn,
                                        CF_CFDP_FileDirective_ACK,
                                        txn->history->peer_eid,
                                        engine_ptr->config.local_eid,
                                        true,
                                        txn->history->seq_num,
                                        0);
    }

    if (!ph)
    {
        ret = CF_SEND_PDU_NO_BUF_AVAIL_ERROR;
    }
    else
    {
        ack = &ph->int_header.ack;

        /*
         * The ACKs generated here always contain the local status.  The CC sent by the remote
         * is stored in fin_cc (S) or eof_cc (R) and if either of these indicated an error from
         * the remote, the local txn_stat will be updated to reflect that.  However if we already
         * had a local error before getting fin/eof we will send back a CC that indicates that.
         */

        ack->ack_directive_code = dir_code;
        ack->ack_subtype_code   = (dir_code == CF_CFDP_FileDirective_FIN);
        ack->cc                 = txn->state_data.peer_cc;
        ack->txn_status         = CF_CFDP_GetAckTxnStatus(txn);

        CF_CFDP_EncodeAck(ph->penc, ack);
        CF_CFDP_SetPduLength(ph);
        CF_CFDP_Send(CF_GetChannelFromTxn(txn), ph);

        CF_TRACE("%s(): Sent ACK, dir_code=%d, cc=%d, st=%d\n",
                 __func__,
                 (int)ack->ack_directive_code,
                 (int)ack->cc,
                 (int)ack->txn_status);
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_SendFin(CF_Transaction_t *txn)
{
    CF_Logical_PduBuffer_t *ph;
    CF_Logical_PduFin_t    *fin;
    CFE_Status_t            ret;
    CF_Engine_t            *engine_ptr = CF_GetEngine();

    ph = CF_CFDP_ConstructPduHeader(txn,
                                    CF_CFDP_FileDirective_FIN,
                                    txn->history->peer_eid,
                                    engine_ptr->config.local_eid,
                                    1,
                                    txn->history->seq_num,
                                    0);
    if (!ph)
    {
        ret = CF_SEND_PDU_NO_BUF_AVAIL_ERROR;
    }
    else
    {
        ret = CFE_SUCCESS;

        fin = &ph->int_header.fin;

        fin->cc            = CF_TxnStatus_To_ConditionCode(txn->history->txn_stat);
        fin->delivery_code = txn->state_data.fin_dc;
        fin->file_status   = txn->state_data.fin_fs;

        if (fin->cc != CF_CFDP_ConditionCode_NO_ERROR)
        {
            CF_CFDP_AppendTlv(&fin->tlv_list, CF_CFDP_TLV_TYPE_ENTITY_ID);
        }

        CF_CFDP_EncodeFin(ph->penc, fin);
        CF_CFDP_SetPduLength(ph);
        CF_CFDP_Send(CF_GetChannelFromTxn(txn), ph);

        CF_TRACE("%s(): Sent FIN, cc=%d, dc=%d, st=%d\n",
                 __func__,
                 (int)fin->cc,
                 (int)fin->delivery_code,
                 (int)fin->file_status);
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_SendNak(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CF_Logical_PduNak_t *nak;

    CF_Assert(CF_CFDP_GetClass(txn) == CF_CFDP_Class_2);

    nak = &ph->int_header.nak;

    /*
     * NOTE: the caller should have already initialized all the fields.
     * This does not need to add anything more to the NAK here
     */

    CF_CFDP_EncodeNak(ph->penc, nak);
    CF_CFDP_SetPduLength(ph);
    CF_CFDP_Send(CF_GetChannelFromTxn(txn), ph);

    /* The timer needs to be armed after this, lack of response will need a re-nak */
    CF_CFDP_ArmAckTimer(txn);

    CF_TRACE("%s(): Sent NAK, segments=%d\n", __func__, (int)nak->segment_list.num_segments);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvPh(CF_Channel_t *chan, CF_Logical_PduBuffer_t *ph)
{
    CFE_Status_t ret = CFE_SUCCESS;

    /*
     * If the source eid, destination eid, or sequence number fields
     * are larger than the sizes configured in the cf platform config
     * file, then reject the PDU.
     */
    if (CF_CFDP_DecodeHeader(ph->pdec, &ph->pdu_header) != CFE_SUCCESS)
    {
        CFE_EVS_SendEvent(CF_PDU_TRUNCATION_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: PDU rejected due to EID/seq number field truncation");
        ++chan->stat.counters.recv.error;
        ret = CF_ERROR;
    }
    /*
     * The "large file" flag is not supported by this implementation yet.
     * This means file sizes and offsets will be 64 bits, so codec routines
     * will need to be updated to understand this.  OSAL also doesn't support
     * 64-bit file access yet.
     */
    else if (CF_CODEC_IS_OK(ph->pdec) && ph->pdu_header.large_flag)
    {
        CFE_EVS_SendEvent(CF_PDU_LARGE_FILE_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: PDU with large file bit received (unsupported)");
        ++chan->stat.counters.recv.error;
        ret = CF_ERROR;
    }
    else
    {
        if (CF_CODEC_IS_OK(ph->pdec) && ph->pdu_header.pdu_type == 0)
        {
            CF_CFDP_DecodeFileDirectiveHeader(ph->pdec, &ph->fdirective);
        }

        if (!CF_CODEC_IS_OK(ph->pdec))
        {
            CFE_EVS_SendEvent(CF_PDU_SHORT_HEADER_ERR_EID,
                              CFE_EVS_EventType_ERROR,
                              "CF: PDU too short (%lu received)",
                              (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
            ++chan->stat.counters.recv.error;
            ret = CF_SHORT_PDU_ERROR;
        }
        else
        {
            /* PDU is ok, so continue processing */
            ++chan->stat.counters.recv.pdu;
        }
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvMd(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    const CF_Logical_PduMd_t *md   = &ph->int_header.md;
    CF_Channel_t             *chan = CF_GetChannelFromTxn(txn);
    int                       lv_ret;
    CFE_Status_t              ret = CFE_SUCCESS;

    CF_CFDP_DecodeMd(ph->pdec, &ph->int_header.md);
    if (!CF_CODEC_IS_OK(ph->pdec))
    {
        CFE_EVS_SendEvent(CF_PDU_MD_SHORT_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: metadata packet too short: %lu bytes received",
                          (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
        ++chan->stat.counters.recv.error;
        ret = CF_PDU_METADATA_ERROR;
    }
    else
    {
        /* R1 can request a FIN */
        txn->flags.com.close_req = md->close_req;

        /* store the expected file size in transaction */
        txn->fsize = md->size;

        /*
         * store the filenames in transaction.
         *
         * NOTE: The "CF_CFDP_CopyStringFromLV()" now knows that the data is supposed to be a C string,
         * and ensures that the output content is properly terminated, so this only needs to check that
         * it worked.
         */
        lv_ret = CF_CFDP_CopyStringFromLV(txn->history->fnames.src_filename,
                                          sizeof(txn->history->fnames.src_filename),
                                          &md->source_filename);
        if (lv_ret < 0)
        {
            CFE_EVS_SendEvent(CF_PDU_INVALID_SRC_LEN_ERR_EID,
                              CFE_EVS_EventType_ERROR,
                              "CF R%d(%lu:%lu): md rejected, invalid length source filename: 0x%02x",
                              CF_CFDP_GetPrintClass(txn),
                              (unsigned long)txn->history->src_eid,
                              (unsigned long)txn->history->seq_num,
                              md->source_filename.length);
            ++chan->stat.counters.recv.error;
            ret = CF_PDU_METADATA_ERROR;
        }
        else
        {
            lv_ret = CF_CFDP_CopyStringFromLV(txn->history->fnames.dst_filename,
                                              sizeof(txn->history->fnames.dst_filename),
                                              &md->dest_filename);
            if (lv_ret < 0)
            {
                CFE_EVS_SendEvent(CF_PDU_INVALID_DST_LEN_ERR_EID,
                                  CFE_EVS_EventType_ERROR,
                                  "CF R%d(%lu:%lu): md rejected, invalid length dest filename: 0x%02x",
                                  CF_CFDP_GetPrintClass(txn),
                                  (unsigned long)txn->history->src_eid,
                                  (unsigned long)txn->history->seq_num,
                                  md->dest_filename.length);
                ++chan->stat.counters.recv.error;
                ret = CF_PDU_METADATA_ERROR;
            }
            else
            {
                CFE_EVS_SendEvent(CF_PDU_MD_RECVD_INF_EID,
                                  CFE_EVS_EventType_INFORMATION,
                                  "CF R%d(%lu:%lu): md received, source: %s, dest: %s",
                                  CF_CFDP_GetPrintClass(txn),
                                  (unsigned long)txn->history->src_eid,
                                  (unsigned long)txn->history->seq_num,
                                  txn->history->fnames.src_filename,
                                  txn->history->fnames.dst_filename);
            }
        }
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvFd(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CFE_Status_t  ret  = CFE_SUCCESS;
    CF_Channel_t *chan = CF_GetChannelFromTxn(txn);

    CF_CFDP_DecodeFileDataHeader(ph->pdec, ph->pdu_header.segment_meta_flag, &ph->int_header.fd);

    /* if the CRC flag is set, need to deduct the size of the CRC from the data - always 32 bits */
    if (CF_CODEC_IS_OK(ph->pdec) && ph->pdu_header.crc_flag)
    {
        if (ph->int_header.fd.data_len < sizeof(CF_CFDP_uint32_t))
        {
            CF_CODEC_SET_DONE(ph->pdec);
        }
        else
        {
            ph->int_header.fd.data_len -= sizeof(CF_CFDP_uint32_t);
        }
    }

    if (!CF_CODEC_IS_OK(ph->pdec))
    {
        CFE_EVS_SendEvent(CF_PDU_FD_SHORT_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: filedata PDU too short: %lu bytes received",
                          (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
        ++chan->stat.counters.recv.error;
        ret = CF_SHORT_PDU_ERROR;
    }
    else if (ph->pdu_header.segment_meta_flag)
    {
        /* If recv PDU has the "segment_meta_flag" set, this is not currently handled in CF. */
        CFE_EVS_SendEvent(CF_PDU_FD_UNSUPPORTED_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: filedata PDU with segment metadata received");
        ++chan->stat.counters.recv.error;
        ret = CF_ERROR;
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvEof(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CFE_Status_t ret = CFE_SUCCESS;

    CF_CFDP_DecodeEof(ph->pdec, &ph->int_header.eof);

    if (!CF_CODEC_IS_OK(ph->pdec))
    {
        CFE_EVS_SendEvent(CF_PDU_EOF_SHORT_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: EOF PDU too short: %lu bytes received",
                          (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
        ret = CF_SHORT_PDU_ERROR;
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvAck(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CFE_Status_t ret = CFE_SUCCESS;

    CF_CFDP_DecodeAck(ph->pdec, &ph->int_header.ack);

    if (!CF_CODEC_IS_OK(ph->pdec))
    {
        CFE_EVS_SendEvent(CF_PDU_ACK_SHORT_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: ACK PDU too short: %lu bytes received",
                          (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
        ret = CF_SHORT_PDU_ERROR;
    }

    /* nothing to do for this one, as all fields are bytes */
    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvFin(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CFE_Status_t ret = CFE_SUCCESS;

    CF_CFDP_DecodeFin(ph->pdec, &ph->int_header.fin);

    if (!CF_CODEC_IS_OK(ph->pdec))
    {
        CFE_EVS_SendEvent(CF_PDU_FIN_SHORT_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: FIN PDU too short: %lu bytes received",
                          (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
        ret = CF_SHORT_PDU_ERROR;
    }

    /* NOTE: right now we don't care about the fault location */
    /* nothing to do for this one. All fields are bytes */
    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_RecvNak(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CFE_Status_t ret = CFE_SUCCESS;

    CF_CFDP_DecodeNak(ph->pdec, &ph->int_header.nak);

    if (!CF_CODEC_IS_OK(ph->pdec))
    {
        CFE_EVS_SendEvent(CF_PDU_NAK_SHORT_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: NAK PDU too short: %lu bytes received",
                          (unsigned long)CF_CODEC_GET_SIZE(ph->pdec));
        ret = CF_SHORT_PDU_ERROR;
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_RecvDrop(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CF_Channel_t *chan = CF_GetChannelFromTxn(txn);
    ++chan->stat.counters.recv.dropped;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_RecvHold(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CF_Channel_t *chan = CF_GetChannelFromTxn(txn);

    /* anything received in this state is considered spurious */
    ++chan->stat.counters.recv.spurious;

    /*
     * Normally we do not expect PDUs for a transaction in holdover, because
     * from the local point of view it is completed and done.  But the reason
     * for the holdover is because the remote side might not have gotten all
     * the acks and could still be [re-]sending us PDUs for anything it does
     * not know we got already.
     *
     * This means that we will continue to accept and respond to the final
     * directive for that respective transaction.
     *
     * If an S2 got FIN, it's possible that the peer missed the
     * FIN-ACK and is sending another FIN.
     *
     * If an R2 got EOF, it's possible that the peer missed the
     * EOF-ACK and is sending another EOF.
     */

    /* currently the only thing we will re-ack is the FIN. */
    if (txn->history->dir == CF_Direction_TX)
    {
        if (ph->fdirective.directive_code == CF_CFDP_FileDirective_FIN)
        {
            CF_CFDP_S_SubstateRecvFin(txn, ph);
        }
    }
    else
    {
        if (ph->fdirective.directive_code == CF_CFDP_FileDirective_EOF)
        {
            CF_CFDP_R_SubstateRecvEof(txn, ph);
        }
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_RecvInit(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    /* if dispatching a txn that is still in INIT, it means something went wrong with
     * the early setup.  It is an error so free the transaction */
    CF_CFDP_FinishTransaction(txn, false);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_AllocChunkList(CF_Transaction_t *txn)
{
    /* all RX transactions will need a chunk list to track file segments */
    txn->chunks = CF_CFDP_FindUnusedChunks(CF_GetChannelFromTxn(txn), txn->history->dir);
    if (txn->chunks == NULL)
    {
        CFE_EVS_SendEvent(CF_CFDP_NO_CHUNKLIST_AVAIL_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: cannot get chunklist -- abandoning transaction %u\n",
                          (unsigned int)txn->history->seq_num);

        CF_CFDP_SetTxnStatus(txn, CF_TxnStatus_NO_RESOURCE);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_SetupTxTransaction(CF_Transaction_t *txn)
{
    /* to be processed this needs a chunklist, get one now */
    if (txn->chunks == NULL)
    {
        CF_CFDP_AllocChunkList(txn);
    }

    /* if all is well then proceed to opening the file */
    if (CF_CFDP_TxnIsOK(txn))
    {
        CF_CFDP_S_Init(txn);
    }

    /* For TX these txns are on the PEND queue, so they must be moved */
    if (!CF_CFDP_TxnIsOK(txn))
    {
        /* Just clean up (the txn never started, no PDUs were sent, no need for holdover) */
        CF_CFDP_RecycleTransaction(txn);
    }
    else
    {
        /* move it to the active queue */
        CF_DequeueTransaction(txn);
        CF_InsertSortPrio(txn, CF_QueueIdx_TX);
        CF_CFDP_ArmInactTimer(txn);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_SetupRxTransaction(CF_Transaction_t *txn, CF_Logical_PduBuffer_t *ph)
{
    CF_Channel_t *chan = CF_GetChannelFromTxn(txn);

    /* this is only reached for a brand-new RX transaction, so the file is now set up
     * for reception, whether or not it ultimately succeeds */
    ++chan->stat.counters.recv.files_started;

    /* only RX transactions dare tread here */
    txn->history->seq_num = ph->pdu_header.sequence_num;

    /* peer_eid is always the remote partner. src_eid is always the transaction source.
     * in this case, they are the same */
    txn->history->peer_eid = ph->pdu_header.source_eid;
    txn->history->src_eid  = ph->pdu_header.source_eid;

    /* all RX transactions will need a chunk list to track file segments */
    if (txn->chunks == NULL)
    {
        CF_CFDP_AllocChunkList(txn);
    }

    /* NOTE: RX transactions are created on-demand by received PDUs, so these always
     * must be retained even if it has already failed.  More PDUs are likely
     * to still arrive and they need to be associable with this Txn.  However we should
     * never put anything with no chunklist into R1 or R2 state, so go direct to holdover
     * if that happens. */
    if (!CF_CFDP_TxnIsOK(txn))
    {
        txn->state = CF_TxnState_HOLD;
    }
    else
    {
        txn->reliable_mode = !ph->pdu_header.txm_mode;
        txn->state         = txn->reliable_mode ? CF_TxnState_R2 : CF_TxnState_R1;

        CF_CFDP_R_Init(txn);
    }

    /* this timer is always needed to eventually recycle this txn */
    CF_CFDP_ArmInactTimer(txn);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_ReceivePdu(CF_Channel_t *chan, CF_Logical_PduBuffer_t *ph)
{
    CF_Transaction_t *txn;
    CF_Engine_t      *engine_ptr = CF_GetEngine();

    /* This decodes the header in the PDU.  If it fails it sends the relevent event
     * and increments any necessary counters. */
    if (CF_CFDP_RecvPh(chan, ph) != CFE_SUCCESS)
    {
        /* drop it, nothing more to do */
        return;
    }

    /* got a valid PDU -- look it up by sequence number */
    txn = CF_FindTransactionBySequenceNumber(chan, ph->pdu_header.sequence_num, ph->pdu_header.source_eid);
    if (txn == NULL)
    {
        /* if no match found, then check if we are the destination entity id.
         * If so then this would be the first PDU of an RX transaction */
        if (ph->pdu_header.destination_eid == engine_ptr->config.local_eid)
        {
            /* we didn't find a match, so assign it to a transaction */
            txn = CF_CFDP_StartRxTransaction(chan);
            if (txn == NULL)
            {
                CFE_EVS_SendEvent(
                    CF_CFDP_RX_DROPPED_ERR_EID,
                    CFE_EVS_EventType_ERROR,
                    "CF: dropping packet from %lu transaction number 0x%08lx due max RX transactions reached",
                    (unsigned long)ph->pdu_header.source_eid,
                    (unsigned long)ph->pdu_header.sequence_num);
            }
            else
            {
                /* set up the new transaction according to fields in the PDU header */
                /* this should put it in the correct R state (R1 or R2) for future dispatch */
                CF_CFDP_SetupRxTransaction(txn, ph);
            }
        }
        else
        {
            CFE_EVS_SendEvent(CF_CFDP_INVALID_DST_ERR_EID,
                              CFE_EVS_EventType_ERROR,
                              "CF: dropping packet for invalid destination eid 0x%lx",
                              (unsigned long)ph->pdu_header.destination_eid);
        }
    }

    if (txn != NULL)
    {
        /* found one! Send it to the transaction state processor */
        CF_Assert(txn->state != CF_TxnState_UNDEF);
        CF_CFDP_DispatchRecv(txn, ph);
    }
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 * Initializes a single channel within the engine.
 * Compatible with CF_ForEachChannel()
 *
 *-----------------------------------------------------------------*/
static int32 CF_CFDP_DoEngineChannelInit(CF_Engine_t *engine_ptr, CF_Channel_t *chan, void *arg)
{
    static const int CF_DIR_MAX_CHUNKS[CF_Direction_NUM][CF_NUM_CHANNELS] = {
        CF_CHANNEL_NUM_RX_CHUNKS_PER_TRANSACTION,
        CF_CHANNEL_NUM_TX_CHUNKS_PER_TRANSACTION
    };

    CF_EngineInitState_t *state = arg;
    CF_CListNode_t      **list_head;
    int                   j;
    int                   k;
    const int             chan_idx = CF_ChannelSelect_AsIndex(CF_GetChannelFromPtr(chan));
    char                  nbuf[64];
    CFE_Status_t          ret;

    /* selectively wipe data within the channel struct -
     * note this struct also contains the config which is already
     * populated and needs to be preserved */

    memset(chan->qs, 0, sizeof(chan->qs));
    memset(chan->cs, 0, sizeof(chan->cs));
    memset(&chan->stat, 0, sizeof(chan->stat));

    chan->pipe        = CFE_SB_INVALID_PIPE;
    chan->sem_id      = OS_OBJECT_ID_UNDEFINED;
    chan->tick_resume = NULL;

    snprintf(nbuf, sizeof(nbuf) - 1, "%s%d", CF_CHANNEL_PIPE_PREFIX, chan_idx);
    ret = CFE_SB_CreatePipe(&chan->pipe, chan->config.pipe_depth_input, nbuf);
    if (ret != CFE_SUCCESS)
    {
        CFE_EVS_SendEvent(CF_CR_CHANNEL_PIPE_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: failed to create pipe %s, returned 0x%08lx",
                          nbuf,
                          (unsigned long)ret);
        return ret;
    }

    ret = CFE_SB_SubscribeLocal(CFE_SB_ValueToMsgId(chan->config.mid_input), chan->pipe, chan->config.pipe_depth_input);
    if (ret != CFE_SUCCESS)
    {
        CFE_EVS_SendEvent(CF_INIT_SUB_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: failed to subscribe to MID 0x%lx, returned 0x%08lx",
                          (unsigned long)chan->config.mid_input,
                          (unsigned long)ret);
        return ret;
    }

    if (chan->config.sem_name[0])
    {
        /*
         * There is a start up race condition because CFE starts all apps at the same time,
         * and if this sem is instantiated by another app, it may not be created yet.
         *
         * Therefore if OSAL returns OS_ERR_NAME_NOT_FOUND, assume this is what is going
         * on, delay a bit and try again.
         */
        ret = OS_ERR_NAME_NOT_FOUND;
        for (j = 0; j < CF_STARTUP_SEM_MAX_RETRIES; ++j)
        {
            ret = OS_CountSemGetIdByName(&chan->sem_id, chan->config.sem_name);

            if (ret != OS_ERR_NAME_NOT_FOUND)
            {
                break;
            }

            OS_TaskDelay(CF_STARTUP_SEM_TASK_DELAY);
        }

        if (ret != OS_SUCCESS)
        {
            CFE_EVS_SendEvent(CF_INIT_SEM_ERR_EID,
                              CFE_EVS_EventType_ERROR,
                              "CF: failed to get sem id for name %s, error=%ld",
                              chan->config.sem_name,
                              (long)ret);
            return ret;
        }
    }

    for (j = 0; j < CF_NUM_TRANSACTIONS_PER_CHANNEL; ++j)
    {
        /* Initially put this on the free list for this channel */
        state->txn->chan_ptr = chan;
        CF_CList_InitNode(&state->txn->cl_node);
        CF_CList_InsertBack_Ex(chan, CF_QueueIdx_FREE, &state->txn->cl_node);
        ++state->txn;

        for (k = 0; k < CF_Direction_NUM; ++k)
        {
            list_head = CF_GetChunkListHead(chan, k);

            CF_ChunkListInit(&state->cw->chunks,
                             CF_DIR_MAX_CHUNKS[k][chan_idx],
                             &engine_ptr->chunk_mem[state->chunk_mem_offset]);
            state->chunk_mem_offset += CF_DIR_MAX_CHUNKS[k][chan_idx];
            CF_CList_InitNode(&state->cw->cl_node);
            CF_CList_InsertBack(list_head, &state->cw->cl_node);

            ++state->cw;
        }
    }

    for (j = 0; j < CF_NUM_HISTORIES_PER_CHANNEL; ++j)
    {
        CF_CList_InitNode(&state->history->cl_node);
        CF_CList_InsertBack_Ex(chan, CF_QueueIdx_HIST_FREE, &state->history->cl_node);

        ++state->history;
    }

    return CFE_SUCCESS;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_InitEngine(CF_Engine_t *engine_ptr)
{
    CFE_Status_t         ret;
    CF_EngineInitState_t state;

    /* NOTE: Selectively clearing members so we do not
     * wipe the configuration data which is also stored here. */

    engine_ptr->seq_num = 0;
    engine_ptr->enabled = false;

    memset(&engine_ptr->out, 0, sizeof(engine_ptr->out));
    memset(&engine_ptr->in, 0, sizeof(engine_ptr->in));

    memset(engine_ptr->transactions, 0, sizeof(engine_ptr->transactions));
    memset(engine_ptr->histories, 0, sizeof(engine_ptr->histories));
    memset(engine_ptr->chunks, 0, sizeof(engine_ptr->chunks));
    memset(engine_ptr->chunk_mem, 0, sizeof(engine_ptr->chunk_mem));

    /* Ensure that the temp directory exists (ignore error if it already exists) */
    OS_mkdir(engine_ptr->config.tmp_dir, 0);

    memset(&state, 0, sizeof(state));
    state.history = engine_ptr->histories;
    state.txn     = engine_ptr->transactions;
    state.cw      = engine_ptr->chunks;

    ret = CF_ForEachChannel(engine_ptr, CF_CFDP_DoEngineChannelInit, &state);

    if (ret == CFE_SUCCESS)
    {
        engine_ptr->enabled = true;
    }

    CF_Assert(state.chunk_mem_offset <= CF_NUM_CHUNKS_ALL_CHANNELS);

    return ret;
}

/*----------------------------------------------------------------
 *
 * Local helper function function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
static void CF_CFDP_S_Tick_SendFileData(CF_Transaction_t *txn)
{
    CF_Channel_t *chan     = CF_GetChannelFromTxn(txn);
    const int     chan_idx = CF_ChannelSelect_AsIndex(CF_GetChannelFromPtr(chan)); /* for perf log */
    uint32        last_outgoing_counter;

    CF_Assert(chan);

    /*
     * Run the TXN - Every call to DispatchTx should produce an outgoing PDU.
     * If it does not, then it means this is blocked for some reason. Do not keep
     * looping the same TXN if it is not making progress.  Exit this loop and
     * come back next tick.
     *
     * On the next tick, the state will be checked by the tick processor and
     * may change out of DATA_NORMAL if necessary.  Otherwise if it stays in
     * DATA_NORMAL we will simply resume.
     *
     * Note the loop here is to adhere to the priority ordering.  Items in the TX
     * queue are ordered by priority so we should focus only on the first entry
     * when sending new file data, then return CF_CLIST_EXIT to stop.  If we exited
     * with CF_CLIST_CONT it would effectively round robin between all entries.
     */
    do
    {
        last_outgoing_counter = chan->stat.outgoing_counter;

        CFE_ES_PerfLogEntry(CF_PERF_ID_PDUSENT(chan_idx));
        CF_CFDP_S_SubstateSendFileData(txn);
        CFE_ES_PerfLogExit(CF_PERF_ID_PDUSENT(chan_idx));

    } while (last_outgoing_counter != chan->stat.outgoing_counter);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_S_Tick_NewData(CF_Transaction_t *txn)
{
    if (!txn->flags.com.suspended && txn->state_data.sub_state == CF_TxSubState_DATA_NORMAL)
    {
        /* this is a candidate for sending data */
        CF_CFDP_S_Tick_SendFileData(txn);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
bool CF_CFDP_StartFirstPending(CF_Channel_t *chan)
{
    CF_Transaction_t *txn;

    if (chan->qs[CF_QueueIdx_PEND] == NULL)
    {
        /* nothing pending */
        return false;
    }

    txn = container_of(chan->qs[CF_QueueIdx_PEND], CF_Transaction_t, cl_node);

    CF_CFDP_SetupTxTransaction(txn);

    /* this did something */
    return true;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CF_CListTraverse_Status_t CF_CFDP_DoTick(CF_CListNode_t *node, void *context)
{
    CF_CListTraverse_Status_t ret  = CF_CLIST_CONT; /* CF_CLIST_CONT means don't tick one, keep looking for cur */
    CF_CFDP_Tick_args_t      *args = (CF_CFDP_Tick_args_t *)context;
    CF_Transaction_t         *txn  = container_of(node, CF_Transaction_t, cl_node);

    if (args->resume_point == NULL || args->resume_point == txn)
    {
        /* found where we left off, so clear that and move on */
        args->resume_point = NULL;
        if (!txn->flags.com.suspended)
        {
            args->fn(txn);
        }

        /* if args->chan->cur was set to not-NULL above, then exit early */
        /* NOTE: if channel is frozen, then tick processing won't have been entered.
         *     so there is no need to check it here */
        if (args->chan->stat.tx_blocked)
        {
            ret = CF_CLIST_EXIT;
        }
    }

    return ret; /* don't tick one, keep looking for cur */
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_CompleteTick(CF_Transaction_t *txn)
{
    CF_Channel_t *chan;

    /* check if the TX is now blocked and if so, record this txn as the resume point */
    chan = CF_GetChannelFromTxn(txn);
    if (chan != NULL && chan->stat.tx_blocked && chan->tick_resume == NULL)
    {
        chan->tick_resume = txn;
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_TickTransactions(CF_Channel_t *chan)
{
    CF_CFDP_Tick_args_t targs;
    int                 q_id;
    uint32              last_counter;
    uint8               curr_state;

    memset(&targs, 0, sizeof(targs));

    targs.chan         = chan;
    targs.resume_point = chan->tick_resume;
    chan->tick_resume  = NULL;

    curr_state = CF_TickState_INIT;

    /*
     * tx_blocked means we ran out of available outgoing messages this wakeup.
     * It would be bad to let deferrable traffic (NAK or new file data PDUs) starve
     * out state msg ticks on the next cycle.
     *
     * If state msg ticks use up all available messages, then we pick up where we left
     * off on the next cycle. (This causes some RX tick counts to be missed,
     * but that's ok. Precise timing isn't required.)
     *
     * This scheme allows the following priority for use of outgoing messages:
     *
     * RX state messages
     * TX state messages
     * NAK response (best effort, could be many)
     * New file data on TX (best effort, could be many)
     */
    while (curr_state < CF_TickState_COMPLETE)
    {
        last_counter = chan->stat.outgoing_counter;

        switch (curr_state)
        {
            case CF_TickState_RX_STATE:
                q_id     = CF_QueueIdx_RX;
                targs.fn = CF_CFDP_R_Tick;
                break;

            case CF_TickState_TX_STATE:
                q_id     = CF_QueueIdx_TX;
                targs.fn = CF_CFDP_S_Tick;
                break;

            case CF_TickState_TX_NAK:
                q_id     = CF_QueueIdx_TX;
                targs.fn = CF_CFDP_S_Tick_Nak;
                break;

            case CF_TickState_TX_FILEDATA:
                /* When we get here we will send new file data. */
                q_id     = CF_QueueIdx_TX;
                targs.fn = CF_CFDP_S_Tick_NewData;
                break;

            default:
                /* Do nothing */
                targs.fn = NULL;
                q_id     = 0;
                break;
        }

        if (targs.fn != NULL)
        {
            CF_CList_Traverse(chan->qs[q_id], CF_CFDP_DoTick, &targs);
        }

        /* If blocked, stop */
        if (chan->stat.tx_blocked)
        {
            break;
        }

        /* transition to next state */
        switch (curr_state)
        {
            case CF_TickState_TX_NAK:
                /* This should be repeated so long as something was produced */
                /* advance state only if the last pass sent nothing */
                if (last_counter == chan->stat.outgoing_counter)
                {
                    ++curr_state;
                }
                break;

            case CF_TickState_TX_PEND:
                /* If we got all the way to here, check the PEND queue in case something
                 * new can be moved into TX active */
                CF_CFDP_StartFirstPending(chan);

                /* always finish after this.  We will start sending PDUs next tick. */
                curr_state = CF_TickState_COMPLETE;
                break;

            default:
                /* For all else, Go to next state */
                ++curr_state;
                break;
        }
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_InitTxnTxFile(CF_Transaction_t *txn,
                           CF_CFDP_Class_t   cfdp_class,
                           uint8             keep,
                           CF_Channel_t     *chan,
                           uint8             priority)
{
    txn->chan_ptr      = chan;
    txn->priority      = priority;
    txn->keep          = keep;
    txn->reliable_mode = (cfdp_class == CF_CFDP_Class_2);
    txn->state         = txn->reliable_mode ? CF_TxnState_S2 : CF_TxnState_S1;
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static void CF_CFDP_TxFile_Initiate(CF_Transaction_t *txn,
                                    CF_CFDP_Class_t   cfdp_class,
                                    uint8             keep,
                                    CF_Channel_t     *chan,
                                    uint8             priority,
                                    CF_EntityId_t     dest_id)
{
    CF_Engine_t *engine_ptr = CF_GetEngine();

    CFE_EVS_SendEvent(CF_CFDP_S_START_SEND_INF_EID,
                      CFE_EVS_EventType_INFORMATION,
                      "CF: start class %d tx of file %lu:%.*s -> %lu:%.*s",
                      cfdp_class + 1,
                      (unsigned long)engine_ptr->config.local_eid,
                      CF_FILENAME_MAX_LEN,
                      txn->history->fnames.src_filename,
                      (unsigned long)dest_id,
                      CF_FILENAME_MAX_LEN,
                      txn->history->fnames.dst_filename);

    CF_CFDP_InitTxnTxFile(txn, cfdp_class, keep, chan, priority);

    /* the file is now set up for transmission, whether or not it ultimately succeeds */
    ++chan->stat.counters.sent.files_started;

    /* Increment sequence number for new transaction */
    ++engine_ptr->seq_num;

    /* Capture info for history */
    txn->history->seq_num  = engine_ptr->seq_num;
    txn->history->src_eid  = engine_ptr->config.local_eid;
    txn->history->peer_eid = dest_id;

    CF_InsertSortPrio(txn, CF_QueueIdx_PEND);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_TxFile(const char     *src_filename,
                            const char     *dst_filename,
                            CF_CFDP_Class_t cfdp_class,
                            uint8           keep,
                            CF_Channel_t   *chan,
                            uint8           priority,
                            CF_EntityId_t   dest_id)
{
    CF_Transaction_t *txn;

    CF_Assert(chan != NULL);

    CFE_Status_t ret = CFE_SUCCESS;

    CF_TRACE("%s(): start, channel=%d\n", __func__, CF_ChannelSelect_AsInt(CF_GetChannelFromPtr(chan)));

    if (chan->stat.num_cmd_tx < CF_MAX_COMMANDED_PLAYBACK_FILES_PER_CHAN)
    {
        txn = CF_FindUnusedTransaction(chan, CF_Direction_TX);
    }
    else
    {
        txn = NULL;
    }

    if (txn == NULL)
    {
        CFE_EVS_SendEvent(CF_CFDP_MAX_CMD_TX_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: max number of commanded files reached");
        ret = CF_ERROR;
    }
    else
    {
        /* NOTE: the caller of this function ensures the provided src and dst filenames are NULL terminated */
        strncpy(txn->history->fnames.src_filename, src_filename, sizeof(txn->history->fnames.src_filename) - 1);
        txn->history->fnames.src_filename[sizeof(txn->history->fnames.src_filename) - 1] = 0;
        strncpy(txn->history->fnames.dst_filename, dst_filename, sizeof(txn->history->fnames.dst_filename) - 1);
        txn->history->fnames.dst_filename[sizeof(txn->history->fnames.dst_filename) - 1] = 0;
        CF_CFDP_TxFile_Initiate(txn, cfdp_class, keep, chan, priority, dest_id);

        ++chan->stat.num_cmd_tx;
        txn->flags.tx.cmd_tx = true;
    }

    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CF_Transaction_t *CF_CFDP_StartRxTransaction(CF_Channel_t *chan)
{
    CF_Transaction_t *txn;

    CF_TRACE("%s(): start, channel=%d\n", __func__, CF_ChannelSelect_AsInt(CF_GetChannelFromPtr(chan)));

    if (chan->stat.q_size[CF_QueueIdx_RX] < CF_MAX_SIMULTANEOUS_RX)
    {
        txn = CF_FindUnusedTransaction(chan, CF_Direction_RX);
    }
    else
    {
        txn = NULL;
    }

    if (txn != NULL)
    {
        /* At this point all we know is that this is an RX transaction */
        txn->flags.com.q_index = CF_QueueIdx_RX;
        CF_CList_InsertBack_Ex(chan, txn->flags.com.q_index, &txn->cl_node);
    }

    return txn;
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static CFE_Status_t CF_CFDP_PlaybackDir_Initiate(CF_Playback_t  *pb,
                                                 const char     *src_filename,
                                                 const char     *dst_filename,
                                                 CF_CFDP_Class_t cfdp_class,
                                                 uint8           keep,
                                                 CF_Channel_t   *chan,
                                                 uint8           priority,
                                                 CF_EntityId_t   dest_id)
{
    CFE_Status_t ret;

    /* make sure the directory can be open */
    ret = OS_DirectoryOpen(&pb->dir_id, src_filename);
    if (ret != OS_SUCCESS)
    {
        CFE_EVS_SendEvent(CF_CFDP_OPENDIR_ERR_EID,
                          CFE_EVS_EventType_ERROR,
                          "CF: failed to open playback directory %s, error=%ld",
                          src_filename,
                          (long)ret);
        ++chan->stat.counters.fault.directory_read;
    }
    else
    {
        pb->diropen    = true;
        pb->busy       = true;
        pb->keep       = keep;
        pb->priority   = priority;
        pb->dest_id    = dest_id;
        pb->cfdp_class = cfdp_class;

        /* NOTE: the caller of this function ensures the provided src and dst filenames are NULL terminated */
        strncpy(pb->fnames.src_filename, src_filename, sizeof(pb->fnames.src_filename) - 1);
        pb->fnames.src_filename[sizeof(pb->fnames.src_filename) - 1] = 0;
        strncpy(pb->fnames.dst_filename, dst_filename, sizeof(pb->fnames.dst_filename) - 1);
        pb->fnames.dst_filename[sizeof(pb->fnames.dst_filename) - 1] = 0;
    }

    /* the executor will start the transfer next cycle */
    return ret;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CFE_Status_t CF_CFDP_PlaybackDir(const char     *src_filename,
                                 const char     *dst_filename,
                                 CF_CFDP_Class_t cfdp_class,
                                 uint8           keep,
                                 CF_Channel_t   *chan,
                                 uint8           priority,
                                 uint16          dest_id)
{
    int            i;
    CF_Playback_t *pb;

    for (i = 0; i < CF_MAX_COMMANDED_PLAYBACK_DIRECTORIES_PER_CHAN; ++i)
    {
        pb = &chan->stat.playback[i];
        if (!pb->busy)
        {
            break;
        }
    }

    if (i == CF_MAX_COMMANDED_PLAYBACK_DIRECTORIES_PER_CHAN)
    {
        CFE_EVS_SendEvent(CF_CFDP_DIR_SLOT_ERR_EID, CFE_EVS_EventType_ERROR, "CF: no playback dir slot available");
        return CF_ERROR;
    }

    return CF_CFDP_PlaybackDir_Initiate(pb, src_filename, dst_filename, cfdp_class, keep, chan, priority, dest_id);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_ProcessPlaybackDirectory(CF_Channel_t *chan, CF_Playback_t *pb)
{
    CF_Transaction_t *txn;
    os_dirent_t       dirent;
    int32             status;

    /* either there's no transaction (first one) or the last one was finished, so check for a new one */

    memset(&dirent, 0, sizeof(dirent));

    while (pb->diropen && (pb->num_ts < CF_NUM_TRANSACTIONS_PER_PLAYBACK))
    {
        if (pb->pending_file[0] == 0)
        {
            CFE_ES_PerfLogEntry(CF_PERF_ID_DIRREAD);
            status = OS_DirectoryRead(pb->dir_id, &dirent);
            CFE_ES_PerfLogExit(CF_PERF_ID_DIRREAD);

            if (status != OS_SUCCESS)
            {
                /* PFTO: can we figure out the difference between "end of dir" and an error? */
                OS_DirectoryClose(pb->dir_id);
                pb->diropen = false;
                break;
            }

            if (!strcmp(dirent.FileName, ".") || !strcmp(dirent.FileName, ".."))
            {
                continue;
            }

            strncpy(pb->pending_file, OS_DIRENTRY_NAME(dirent), sizeof(pb->pending_file) - 1);
            pb->pending_file[sizeof(pb->pending_file) - 1] = 0;
        }
        else
        {
            txn = CF_FindUnusedTransaction(chan, CF_Direction_TX);
            if (txn == NULL)
            {
                /* while not expected this can certainly happen, because
                 * rx transactions consume in these as well. */
                /* should not need to do anything special, will come back next tick */
                break;
            }

            snprintf(txn->history->fnames.src_filename,
                     sizeof(txn->history->fnames.src_filename),
                     "%.*s/%.*s",
                     CF_FILENAME_MAX_PATH - 1,
                     pb->fnames.src_filename,
                     CF_FILENAME_MAX_NAME - 1,
                     pb->pending_file);
            snprintf(txn->history->fnames.dst_filename,
                     sizeof(txn->history->fnames.dst_filename),
                     "%.*s/%.*s",
                     CF_FILENAME_MAX_PATH - 1,
                     pb->fnames.dst_filename,
                     CF_FILENAME_MAX_NAME - 1,
                     pb->pending_file);

            CF_CFDP_TxFile_Initiate(txn, pb->cfdp_class, pb->keep, chan, pb->priority, pb->dest_id);

            txn->pb = pb;
            ++pb->num_ts;

            pb->pending_file[0] = 0; /* continue reading dir */
        }
    }

    if (!pb->diropen && !pb->num_ts)
    {
        /* the directory has been exhausted, and there are no more active transactions
         * for this playback -- so mark it as not busy */
        pb->busy = false;
    }
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static void CF_CFDP_UpdatePollPbCounted(CF_Playback_t *pb, int up, uint8 *counter)
{
    if (pb->counted != up)
    {
        /* only handle on state change */
        pb->counted = !!up; /* !! ensure 0 or 1, should be optimized out */

        if (up)
        {
            ++*counter;
        }
        else
        {
            CF_Assert(*counter); /* sanity check it isn't zero */
            --*counter;
        }
    }
}

/*----------------------------------------------------------------
 *
 * Internal helper routine only, not part of API.
 *
 *-----------------------------------------------------------------*/
static void CF_CFDP_ProcessPlaybackDirectories(CF_Channel_t *chan)
{
    int i;

    for (i = 0; i < CF_MAX_COMMANDED_PLAYBACK_DIRECTORIES_PER_CHAN; ++i)
    {
        CF_CFDP_ProcessPlaybackDirectory(chan, &chan->stat.playback[i]);
        CF_CFDP_UpdatePollPbCounted(&chan->stat.playback[i], chan->stat.playback[i].busy, &chan->stat.playback_counter);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_ProcessPollingDirectories(CF_Channel_t *chan)
{
    CF_Poll_t                  *poll;
    const CF_LocalChanConfig_t *cc;
    const CF_LocalPdConfig_t   *pd;
    int                         i;
    int                         count_check;
    int                         ret;

    for (i = 0; i < CF_MAX_POLLING_DIR_PER_CHAN; ++i)
    {
        poll        = &chan->stat.poll[i];
        cc          = &chan->config;
        pd          = &cc->polldir[i];
        count_check = 0;

        if (pd->enabled)
        {
            if (!poll->pb.busy && !poll->pb.num_ts)
            {
                if (!poll->timer_set && pd->interval_sec)
                {
                    /* timer was not set, so set it now */
                    CF_Timer_InitRelSec(&poll->interval_timer, pd->interval_sec);
                    poll->timer_set = true;
                }
                else if (CF_Timer_Expired(&poll->interval_timer))
                {
                    /* the timer has expired */
                    ret = CF_CFDP_PlaybackDir_Initiate(&poll->pb,
                                                       pd->src_dir,
                                                       pd->dst_dir,
                                                       pd->cfdp_class,
                                                       0,
                                                       chan,
                                                       pd->priority,
                                                       pd->dest_eid);
                    if (!ret)
                    {
                        poll->timer_set = false;
                    }
                    else
                    {
                        /* error occurred in playback directory, so reset the timer */
                        /* an event is sent in CF_CFDP_PlaybackDir_Initiate so there is no reason to
                         * to have another here */
                        CF_Timer_InitRelSec(&poll->interval_timer, pd->interval_sec);
                    }
                }
                else
                {
                    CF_Timer_Tick(&poll->interval_timer);
                }
            }
            else
            {
                /* playback is active, so step it */
                CF_CFDP_ProcessPlaybackDirectory(chan, &poll->pb);
            }

            count_check = 1;
        }

        CF_CFDP_UpdatePollPbCounted(&poll->pb, count_check, &chan->stat.poll_counter);
    }
}

/*----------------------------------------------------------------
 *
 * Local helper function
 * Cycles a single channel within the CFDP engine
 * Compatible with CF_ForEachChannel()
 *
 *-----------------------------------------------------------------*/
static int32 CF_CFDP_DoEngineChannelCycle(CF_Engine_t *engine_ptr, CF_Channel_t *chan, void *arg)
{
    chan->stat.outgoing_counter = 0;
    chan->stat.tx_blocked       = false;

    /* consume all received messages, even if channel is frozen */
    CF_CFDP_ReceiveMessage(chan);

    if (!chan->stat.frozen)
    {
        /* cycle all transactions (tick) */
        CF_CFDP_TickTransactions(chan);

        CF_CFDP_ProcessPlaybackDirectories(chan);
        CF_CFDP_ProcessPollingDirectories(chan);
    }

    return CFE_SUCCESS;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_CycleEngine(void)
{
    CF_Engine_t *engine_ptr = CF_GetEngine();

    if (engine_ptr->enabled)
    {
        CF_ForEachChannel(engine_ptr, CF_CFDP_DoEngineChannelCycle, NULL);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_FinishTransaction(CF_Transaction_t *txn, bool keep_history)
{
    CF_Channel_t *chan;

    CF_TRACE("%s(): seq=%d\n", __func__, txn->history ? (int)txn->history->seq_num : -1);

    if (txn->flags.com.q_index == CF_QueueIdx_FREE)
    {
        CFE_EVS_SendEvent(CF_RESET_FREED_XACT_DBG_EID,
                          CFE_EVS_EventType_DEBUG,
                          "CF: attempt to reset a transaction that has already been freed");
        return;
    }

    chan = CF_GetChannelFromTxn(txn);

    /* this should always be */
    CF_Assert(chan != NULL);

    if (OS_ObjectIdDefined(txn->fd))
    {
        CF_WrappedClose(txn->fd);
        txn->fd = OS_OBJECT_ID_UNDEFINED;
    }

    if (txn->history != NULL)
    {
        CF_CFDP_SendEotPkt(txn);

        if (txn->history->dir == CF_Direction_TX)
        {
            if (txn->flags.tx.cmd_tx)
            {
                CF_Assert(chan->stat.num_cmd_tx); /* sanity check */
                --chan->stat.num_cmd_tx;
            }

            /* Abandon can interrupt any substate. Only FIN acknowledgments and the
             * holdover timer should still be serviced after the file is closed. */
            txn->state_data.sub_state    = CF_TxSubState_COMPLETE;
            txn->flags.tx.send_md        = false;
            txn->flags.tx.send_eof       = false;
            txn->flags.tx.fd_nak_pending = false;

            /* PEND entries would be started instead of ticked for holdover. */
            if (txn->flags.com.q_index == CF_QueueIdx_PEND)
            {
                CF_DequeueTransaction(txn);
                CF_InsertSortPrio(txn, CF_QueueIdx_TX);
            }
        }

        txn->flags.com.keep_history = keep_history;
    }

    if (txn->pb)
    {
        /* a playback's transaction is now done, decrement the playback counter */
        CF_Assert(txn->pb->num_ts);
        --txn->pb->num_ts;
    }

    /* Put this transaction into the holdover state, inactivity timer will recycle it */
    txn->flags.com.suspended = false;
    txn->state               = CF_TxnState_HOLD;
    CF_CFDP_ArmInactTimer(txn);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_RecycleTransaction(CF_Transaction_t *txn)
{
    CF_Channel_t    *chan;
    CF_CListNode_t **chunklist_head;
    CF_QueueIdx_t    hist_destq;

    CF_TRACE("%s(): seq=%d\n", __func__, txn->history ? (int)txn->history->seq_num : -1);

    /* File should have been closed by the state machine, but if
     * it still hanging open at this point, close it now so its not leaked.
     * This is not normal/expected so log it if this happens. */
    if (OS_ObjectIdDefined(txn->fd))
    {
        CFE_ES_WriteToSysLog("%s(): Closing dangling file handle: %lu\n", __func__, OS_ObjectIdToInteger(txn->fd));
        CF_WrappedClose(txn->fd);
        txn->fd = OS_OBJECT_ID_UNDEFINED;
    }

    chan = CF_GetChannelFromTxn(txn);

    /* this should always be */
    if (chan != NULL && txn->history != NULL)
    {
        CF_DequeueTransaction(txn); /* this makes it "float" (not in any queue) */

        if (txn->chunks != NULL)
        {
            chunklist_head = CF_GetChunkListHead(chan, txn->history->dir);
            if (chunklist_head != NULL)
            {
                CF_CList_InsertBack(chunklist_head, &txn->chunks->cl_node);
                txn->chunks = NULL;
            }
        }

        if (txn->flags.com.keep_history)
        {
            /* move transaction history to history queue */
            hist_destq = CF_QueueIdx_HIST;
        }
        else
        {
            hist_destq = CF_QueueIdx_HIST_FREE;
        }

        CF_CList_InsertBack_Ex(chan, hist_destq, &txn->history->cl_node);
        txn->history = NULL;
    }

    /* this wipes it and puts it back onto the list to be found by
     * CF_FindUnusedTransaction().  Need to preserve the chan_num
     * and keep it associated with this channel, though. */
    CF_FreeTransaction(txn);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp_r.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_SetTxnStatus(CF_Transaction_t *txn, CF_TxnStatus_t txn_stat)
{
    if (CF_CFDP_TxnIsOK(txn))
    {
        txn->history->txn_stat = txn_stat;
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp_r.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CF_TxnStatus_t CF_CFDP_GetTxnStatus(const CF_Transaction_t *txn)
{
    if (txn->history == NULL)
    {
        return CF_TxnStatus_NO_RESOURCE;
    }

    return txn->history->txn_stat;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp_r.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CF_TxnStatus_t CF_CFDP_TxnIsOK(const CF_Transaction_t *txn)
{
    return (!CF_TxnStatus_IsError(CF_CFDP_GetTxnStatus(txn)));
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_SendEotPkt(CF_Transaction_t *txn)
{
    CF_EotPacket_t  *EotPktPtr;
    CFE_SB_Buffer_t *BufPtr;

    /*
    ** Get a Message block of memory and initialize it
    */
    BufPtr = CFE_SB_AllocateMessageBuffer(sizeof(*EotPktPtr));

    if (BufPtr != NULL)
    {
        EotPktPtr = (void *)BufPtr;

        CFE_MSG_Init(CFE_MSG_PTR(EotPktPtr->TelemetryHeader), CFE_SB_ValueToMsgId(CF_EOT_TLM_MID), sizeof(*EotPktPtr));

        EotPktPtr->Payload.channel    = CF_ChannelSelect_AsInt(CF_GetChannelFromPtr(CF_GetChannelFromTxn(txn)));
        EotPktPtr->Payload.direction  = txn->history->dir;
        EotPktPtr->Payload.fnames     = txn->history->fnames;
        EotPktPtr->Payload.state      = txn->state;
        EotPktPtr->Payload.txn_stat   = txn->history->txn_stat;
        EotPktPtr->Payload.src_eid    = txn->history->src_eid;
        EotPktPtr->Payload.peer_eid   = txn->history->peer_eid;
        EotPktPtr->Payload.seq_num    = txn->history->seq_num;
        EotPktPtr->Payload.fsize      = txn->fsize;
        EotPktPtr->Payload.crc_result = txn->crc.result;

        /*
        ** Timestamp and send eod of transaction telemetry
        */
        CFE_SB_TimeStampMsg(CFE_MSG_PTR(EotPktPtr->TelemetryHeader));
        CFE_SB_TransmitBuffer(BufPtr, true);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
int CF_CFDP_CopyStringFromLV(char *buf, size_t buf_maxsz, const CF_Logical_Lv_t *src_lv)
{
    if (src_lv->length < buf_maxsz)
    {
        memcpy(buf, src_lv->data_ptr, src_lv->length);
        buf[src_lv->length] = 0;
        return src_lv->length;
    }

    /* ensure output is empty */
    buf[0] = 0;
    return CF_ERROR; /* invalid len in lv? */
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_CancelTransaction(CF_Transaction_t *txn)
{
    if (!txn->flags.com.canceled)
    {
        /* Just set the flag, state machine will close it out */
        txn->flags.com.canceled = true;
        CF_CFDP_SetTxnStatus(txn, CF_TxnStatus_CANCEL_REQUEST_RECEIVED);
    }
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
CF_CListTraverse_Status_t CF_CFDP_CloseFiles(CF_CListNode_t *node, void *context)
{
    CF_Transaction_t *txn = container_of(node, CF_Transaction_t, cl_node);
    if (OS_ObjectIdDefined(txn->fd))
    {
        CF_WrappedClose(txn->fd);
    }
    return CF_CLIST_CONT;
}

/*----------------------------------------------------------------
 *
 * Local helper function
 * Closes/shuts down a single channel within the CFDP engine
 * Compatible with CF_ForEachChannel()
 *
 *-----------------------------------------------------------------*/
static int32 CF_CFDP_DoCloseChannel(CF_Engine_t *engine_ptr, CF_Channel_t *chan, void *arg)
{
    static const CF_QueueIdx_t CLOSE_QUEUES[] = { CF_QueueIdx_RX, CF_QueueIdx_TX };

    int j;

    /* first, close all active files */
    for (j = 0; j < (sizeof(CLOSE_QUEUES) / sizeof(CLOSE_QUEUES[0])); ++j)
    {
        CF_CList_Traverse(chan->qs[CLOSE_QUEUES[j]], CF_CFDP_CloseFiles, NULL);
    }

    /* any playback directories need to have their directory ids closed */
    for (j = 0; j < CF_MAX_COMMANDED_PLAYBACK_DIRECTORIES_PER_CHAN; ++j)
    {
        if (chan->stat.playback[j].busy)
        {
            OS_DirectoryClose(chan->stat.playback[j].dir_id);
        }
    }

    for (j = 0; j < CF_MAX_POLLING_DIR_PER_CHAN; ++j)
    {
        if (chan->stat.poll[j].pb.busy)
        {
            OS_DirectoryClose(chan->stat.poll[j].pb.dir_id);
        }
    }

    /* finally all queue counters must be reset */
    memset(&chan->stat.q_size, 0, sizeof(chan->stat.q_size));

    /* SAD: Suppress Ignored Return Value warning from CodeSonar.  CFE_SB_DeletePipe() will send event message if
     * there is any error */
    (void)CFE_SB_DeletePipe(chan->pipe);

    return CFE_SUCCESS;
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_DisableEngine(void)
{
    CF_Engine_t *engine_ptr = CF_GetEngine();

    engine_ptr->enabled = false;
    CF_ForEachChannel(engine_ptr, CF_CFDP_DoCloseChannel, NULL);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp_r.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
void CF_CFDP_GetTempName(const CF_History_t *hist, char *FileNameBuf, size_t FileNameSize)
{
    CF_Engine_t *engine_ptr = CF_GetEngine();

    snprintf(FileNameBuf,
             FileNameSize,
             "%.*s/%lu_%lu.tmp",
             CF_FILENAME_MAX_PATH - 1,
             engine_ptr->config.tmp_dir,
             (unsigned long)hist->src_eid,
             (unsigned long)hist->seq_num);
}

/*----------------------------------------------------------------
 *
 * Application-scope internal function
 * See description in cf_cfdp.h for argument/return detail
 *
 *-----------------------------------------------------------------*/
const char *CF_CFDP_GetMoveTarget(const char *dest_dir, const char *subject_file, char *dest_buf, size_t dest_size)
{
    const char *result;
    const char *filename;
    int         dest_path_len;

    result = NULL;
    if (dest_dir != NULL && dest_dir[0] != 0)
    {
        filename = strrchr(subject_file, '/');
        if (filename == NULL)
        {
            filename = subject_file; /* not in a dir */
        }
        else
        {
            ++filename;
        }

        dest_path_len = snprintf(dest_buf, dest_size, "%s/%s", dest_dir, filename);
        if (dest_path_len >= dest_size && dest_size > 2)
        {
            /* Mark character before zero terminator to indicate truncation */
            dest_buf[dest_size - 2] = CF_FILENAME_TRUNCATED;

            /* Send event describing that the path would be truncated */
            CFE_EVS_SendEvent(CF_EID_INF_CFDP_BUF_EXCEED,
                              CFE_EVS_EventType_INFORMATION,
                              "CF: destination has been truncated to %s",
                              dest_buf);
        }

        result = dest_buf;
    }

    return result;
}
