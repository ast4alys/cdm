// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "../core/download_record.h"
#include "ipc_protocol.h"
#include <stddef.h>

_Static_assert(offsetof(Queue, rules) == 688, "legacy queue row");
_Static_assert(sizeof(Queue) == 720, "v2 queue row");

bool ipc_request_header_valid(const MsgHeader *header) {
  if (header->length > IPC_MAX_FRAME_SIZE)
    return false;

  switch (header->type) {
  case MSG_REPLACE_ADDRESS_V1:
  case MSG_REFRESH_WAIT_V1:
  case MSG_MANIFEST_PROBE_V1:
  case MSG_ADD_MANIFEST_V1:
  case MSG_YOUTUBE_CONTEXT_V1:
    return header->length >= 2;
  case MSG_ADD_DOWNLOAD:
  case MSG_ADD_DOWNLOAD_AUTO:
  case MSG_ADD_DOWNLOAD_V2:
  case MSG_ADD_DOWNLOAD_V3:
  case MSG_ADD_DOWNLOAD_MIRRORS_V1:
  case MSG_ADD_DOWNLOAD_V4:
  case MSG_BROWSER_OFFER:
  case MSG_BROWSER_OFFER_V2:
  case MSG_BROWSER_OFFER_YOUTUBE_V1:
  case MSG_BROWSER_OFFER_YOUTUBE_V2:
  case MSG_BROWSER_OFFER_MEDIA_V3:
  case MSG_BROWSER_OFFER_FORMAT_V1:
  case MSG_BROWSER_OFFER_PUBLIC_FORMAT_V1:
  case MSG_BROWSER_CONFIRM_MEDIA_V1:
  case MSG_BROWSER_CONFIRM_CATEGORY_V1:
    return header->length <= IPC_MAX_FRAME_SIZE;
  case MSG_PAUSE:
  case MSG_RESUME:
  case MSG_REFRESH_URL:
  case MSG_CANCEL:
    return header->length == sizeof(uint32_t);
  case MSG_MIRROR_ADD_V1:
  case MSG_MIRROR_REMOVE_V1:
    return header->length > sizeof(uint32_t) &&
           header->length < sizeof(uint32_t) + IPC_MAX_URL_LEN;
  case MSG_MIRROR_LIST_V1:
  case MSG_GET_DETAILS_V3:
    return header->length == sizeof(uint32_t);
  case MSG_GET_DETAILS:
  case MSG_GET_DETAILS_V2:
  case MSG_BROWSER_GET_OFFER:
  case MSG_BROWSER_KIND_INFO_V1:
  case MSG_BROWSER_SITE_CAPABILITY_V1:
  case MSG_BROWSER_FORMAT_INFO_V1:
  case MSG_BROWSER_CONTEXT_INFO_V1:
  case MSG_BROWSER_DISMISS:
  case MSG_BROWSER_SUBSCRIBE_PROGRESS:
  case MSG_BROWSER_MEDIA_INFO_V1:
    return header->length == sizeof(uint32_t);
  case MSG_BROWSER_CONFIRM:
  case MSG_BROWSER_CONFIRM_V2:
  case MSG_BROWSER_CONFIRM_AUTO_V1:
  case MSG_BROWSER_CONFIRM_SITE_V1:
    return header->length >= sizeof(uint32_t) * 2 &&
           header->length <= sizeof(uint32_t) * 2 + IPC_MAX_PATH_LEN - 1;
  case MSG_IMPORT_JSON_V1:
    return header->length >= 2 && header->length <= IPC_MAX_PATH_LEN;
  case MSG_REMOVE_DOWNLOAD:
    return header->length == sizeof(uint32_t) + sizeof(uint8_t);
  case MSG_QUEUE_CREATE:
  case MSG_QUEUE_UPDATE:
    return header->length == offsetof(Queue, rules);
  case MSG_QUEUE_CREATE_V2:
  case MSG_QUEUE_UPDATE_V2:
    return header->length == sizeof(Queue);
  case MSG_CATEGORY_CREATE_V1:
  case MSG_CATEGORY_UPDATE_V1:
    return header->length == sizeof(IpcCategoryV1);
  case MSG_ASSIGN_CATEGORY_V1:
    return header->length >= 2 * sizeof(uint32_t) &&
           header->length % sizeof(uint32_t) == 0;
  case MSG_CATEGORY_DELETE_V1:
    return header->length == sizeof(uint32_t);
  case MSG_QUEUE_DELETE:
    return header->length == sizeof(uint32_t);
  case MSG_SET_SPEED_LIMIT_V1:
    return header->length == sizeof(uint32_t) + sizeof(uint64_t);
  case MSG_QUEUE_REORDER:
    return header->length == sizeof(uint32_t) + sizeof(int32_t);
  case MSG_LIST_PAGE:
  case MSG_LIST_PAGE_WITH_SIZE:
  case MSG_LIST_PAGE_WITH_CATEGORY_V1:
  case MSG_LIST_PAGE_WITH_CATEGORY_V2:
  case MSG_EXPORT_PAGE_V1:
    return header->length == sizeof(uint32_t) * 2;
  case MSG_LIST:
  case MSG_LIST_ALL:
  case MSG_SUBSCRIBE:
  case MSG_SUBSCRIBE_V2:
  case MSG_RELOAD_CONFIG:
  case MSG_HELLO:
  case MSG_QUEUE_LIST_V2:
  case MSG_QUEUE_LIST:
  case MSG_CATEGORY_LIST_V1:
  case MSG_CONFIG_GET_V1:
  case MSG_BROWSER_OFFER_SUBSCRIBE_V1:
  case MSG_YOUTUBE_CONTEXT_SUBSCRIBE_V1:
    return header->length == 0;
  case MSG_CONFIG_SET_V1:
    return header->length >= 2 && header->length <= IPC_MAX_FRAME_SIZE;
  case MSG_UPDATE_STATUS_V1:
  case MSG_UPDATE_DOWNLOAD_V1:
  case MSG_UPDATE_APPLY_V1:
    return header->length == 0;
  case MSG_UPDATE_CHECK_V1:
    return header->length <= IPC_MAX_FRAME_SIZE;
  default:
    return false;
  }
}
