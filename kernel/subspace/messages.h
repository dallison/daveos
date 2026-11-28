#pragma once

/*
 * Subspace control-plane messages (local-only v1 subset).
 * Wire format: ROS1-style via ros_serdes.h.
 * Request/Response: uint32 which + body.
 */

#include "subspace/ros_serdes.h"

#include <cstdint>
#include <string>
#include <vector>

namespace subspace {

enum class RequestKind : uint32_t {
  Init = 1,
  CreatePublisher = 2,
  CreateSubscriber = 3,
  GetTriggers = 4,
  RemovePublisher = 5,
  RemoveSubscriber = 6,
  GetChannelInfo = 7,
  GetChannelStats = 8,
  ResizeChannel = 9,
  GetBuffers = 10,
};

enum class ResponseKind : uint32_t {
  Init = 1,
  CreatePublisher = 2,
  CreateSubscriber = 3,
  GetTriggers = 4,
  RemovePublisher = 5,
  RemoveSubscriber = 6,
  GetChannelInfo = 7,
  GetChannelStats = 8,
  ResizeChannel = 9,
  GetBuffers = 10,
};

struct InitRequest {
  std::string client_name;
  int32_t max_channels = 0;
  int32_t max_slot_owners = 0;
  int32_t max_buffers = 0;
};

struct InitResponse {
  int32_t scb_fd_index = -1;
  int64_t session_id = 0;
  int32_t user_id = 0;
  int32_t group_id = 0;
  std::string error;
};

struct CreatePublisherRequest {
  std::string channel_name;
  int32_t num_slots = 0;
  int64_t slot_size = 0;
  bool is_local = true;
  bool is_reliable = false;
  std::vector<uint8_t> type;
  bool is_fixed_size = false;
  int32_t checksum_size = 0;
  int32_t metadata_size = 0;
  int32_t publisher_id = -1;
  int32_t max_outstanding_slot_leases = 0;
  int64_t max_slot_size = 0;
  bool notify_retirement = false;
};

struct CreatePublisherResponse {
  std::string error;
  int32_t channel_id = -1;
  int32_t publisher_id = -1;
  int32_t ccb_fd_index = -1;
  int32_t bcb_fd_index = -1;
  int32_t pub_poll_fd_index = -1;
  int32_t pub_trigger_fd_index = -1;
  std::vector<int32_t> sub_trigger_fd_indexes;
  int32_t num_sub_updates = 0;
  std::vector<uint8_t> type;
  int32_t retirement_fd_index = -1;
  std::vector<int32_t> retirement_fd_indexes;
  int32_t num_slots = 0;
};

struct CreateSubscriberRequest {
  std::string channel_name;
  int32_t subscriber_id = -1;
  bool is_reliable = false;
  std::vector<uint8_t> type;
  int32_t max_active_messages = 1;
  int32_t max_subscribers = 0;
  bool is_local = true;
};

struct CreateSubscriberResponse {
  std::string error;
  int32_t channel_id = -1;
  int32_t subscriber_id = -1;
  int32_t ccb_fd_index = -1;
  int32_t bcb_fd_index = -1;
  int32_t trigger_fd_index = -1;
  int32_t poll_fd_index = -1;
  int64_t slot_size = 0;
  int32_t num_slots = 0;
  std::vector<int32_t> reliable_pub_trigger_fd_indexes;
  int32_t num_pub_updates = 0;
  std::vector<uint8_t> type;
  std::vector<int32_t> retirement_fd_indexes;
  int32_t checksum_size = 0;
  int32_t metadata_size = 0;
  std::string resolved_channel_name;
};

struct GetTriggersRequest {
  std::string channel_name;
};

struct GetTriggersResponse {
  std::string error;
  std::vector<int32_t> reliable_pub_trigger_fd_indexes;
  std::vector<int32_t> sub_trigger_fd_indexes;
  std::vector<int32_t> retirement_fd_indexes;
};

struct RemovePublisherRequest {
  std::string channel_name;
  int32_t publisher_id = -1;
};

struct RemovePublisherResponse {
  std::string error;
};

struct RemoveSubscriberRequest {
  std::string channel_name;
  int32_t subscriber_id = -1;
};

struct RemoveSubscriberResponse {
  std::string error;
};

struct ChannelInfo {
  std::string name;
  int64_t slot_size = 0;
  int32_t num_slots = 0;
  std::vector<uint8_t> type;
  int32_t num_pubs = 0;
  int32_t num_subs = 0;
  bool is_reliable = false;
  bool is_local = true;
};

struct GetChannelInfoRequest {
  std::string channel_name; /* empty = all */
};

struct GetChannelInfoResponse {
  std::string error;
  std::vector<ChannelInfo> channels;
};

struct ChannelStats {
  std::string name;
  uint64_t total_bytes = 0;
  uint64_t total_messages = 0;
  uint64_t total_drops = 0;
  int64_t max_message_size = 0;
  int32_t num_pubs = 0;
  int32_t num_subs = 0;
};

struct GetChannelStatsRequest {
  std::string channel_name; /* empty = all */
};

struct GetChannelStatsResponse {
  std::string error;
  std::vector<ChannelStats> channels;
};

struct ResizeChannelRequest {
  std::string channel_name;
  int64_t new_slot_size = 0;
};

struct ResizeChannelResponse {
  std::string error;
  int64_t slot_size = 0;
  int32_t num_buffers = 0;
  int32_t new_buffer_fd_index = -1; /* newest buffer; -1 if unchanged */
  int32_t buffer_index = -1;       /* index of newest buffer */
};

struct GetBuffersRequest {
  std::string channel_name;
};

struct GetBuffersResponse {
  std::string error;
  int64_t slot_size = 0;
  int32_t num_buffers = 0;
  /* fd indexes for buffers[0..num_buffers); parallel to channel order. */
  std::vector<int32_t> buffer_fd_indexes;
};

struct Request {
  RequestKind which = RequestKind::Init;
  InitRequest init;
  CreatePublisherRequest create_publisher;
  CreateSubscriberRequest create_subscriber;
  GetTriggersRequest get_triggers;
  RemovePublisherRequest remove_publisher;
  RemoveSubscriberRequest remove_subscriber;
  GetChannelInfoRequest get_channel_info;
  GetChannelStatsRequest get_channel_stats;
  ResizeChannelRequest resize_channel;
  GetBuffersRequest get_buffers;
};

struct Response {
  ResponseKind which = ResponseKind::Init;
  InitResponse init;
  CreatePublisherResponse create_publisher;
  CreateSubscriberResponse create_subscriber;
  GetTriggersResponse get_triggers;
  RemovePublisherResponse remove_publisher;
  RemoveSubscriberResponse remove_subscriber;
  GetChannelInfoResponse get_channel_info;
  GetChannelStatsResponse get_channel_stats;
  ResizeChannelResponse resize_channel;
  GetBuffersResponse get_buffers;
};

/* --- serialize / deserialize --- */

inline KStatus ser_bool(ros::Writer& w, bool v) {
  return w.write_pod(static_cast<uint8_t>(v ? 1 : 0));
}

inline KStatus deser_bool(ros::Reader& r, bool* v) {
  uint8_t b = 0;
  if (auto st = r.read_pod(&b); !st) {
    return st;
  }
  *v = b != 0;
  return kok();
}

inline KStatus serialize(ros::Writer& w, const InitRequest& m) {
  if (auto st = w.write_string(m.client_name); !st) return st;
  if (auto st = w.write_pod(m.max_channels); !st) return st;
  if (auto st = w.write_pod(m.max_slot_owners); !st) return st;
  return w.write_pod(m.max_buffers);
}

inline KStatus deserialize(ros::Reader& r, InitRequest* m) {
  if (auto st = r.read_string(&m->client_name); !st) return st;
  if (auto st = r.read_pod(&m->max_channels); !st) return st;
  if (auto st = r.read_pod(&m->max_slot_owners); !st) return st;
  return r.read_pod(&m->max_buffers);
}

inline KStatus serialize(ros::Writer& w, const InitResponse& m) {
  if (auto st = w.write_pod(m.scb_fd_index); !st) return st;
  if (auto st = w.write_pod(m.session_id); !st) return st;
  if (auto st = w.write_pod(m.user_id); !st) return st;
  if (auto st = w.write_pod(m.group_id); !st) return st;
  return w.write_string(m.error);
}

inline KStatus deserialize(ros::Reader& r, InitResponse* m) {
  if (auto st = r.read_pod(&m->scb_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->session_id); !st) return st;
  if (auto st = r.read_pod(&m->user_id); !st) return st;
  if (auto st = r.read_pod(&m->group_id); !st) return st;
  return r.read_string(&m->error);
}

inline KStatus serialize(ros::Writer& w, const CreatePublisherRequest& m) {
  if (auto st = w.write_string(m.channel_name); !st) return st;
  if (auto st = w.write_pod(m.num_slots); !st) return st;
  if (auto st = w.write_pod(m.slot_size); !st) return st;
  if (auto st = ser_bool(w, m.is_local); !st) return st;
  if (auto st = ser_bool(w, m.is_reliable); !st) return st;
  if (auto st = w.write_byte_vec(m.type); !st) return st;
  if (auto st = ser_bool(w, m.is_fixed_size); !st) return st;
  if (auto st = w.write_pod(m.checksum_size); !st) return st;
  if (auto st = w.write_pod(m.metadata_size); !st) return st;
  if (auto st = w.write_pod(m.publisher_id); !st) return st;
  if (auto st = w.write_pod(m.max_outstanding_slot_leases); !st) return st;
  if (auto st = w.write_pod(m.max_slot_size); !st) return st;
  return ser_bool(w, m.notify_retirement);
}

inline KStatus deserialize(ros::Reader& r, CreatePublisherRequest* m) {
  if (auto st = r.read_string(&m->channel_name); !st) return st;
  if (auto st = r.read_pod(&m->num_slots); !st) return st;
  if (auto st = r.read_pod(&m->slot_size); !st) return st;
  if (auto st = deser_bool(r, &m->is_local); !st) return st;
  if (auto st = deser_bool(r, &m->is_reliable); !st) return st;
  if (auto st = r.read_byte_vec(&m->type); !st) return st;
  if (auto st = deser_bool(r, &m->is_fixed_size); !st) return st;
  if (auto st = r.read_pod(&m->checksum_size); !st) return st;
  if (auto st = r.read_pod(&m->metadata_size); !st) return st;
  if (auto st = r.read_pod(&m->publisher_id); !st) return st;
  if (auto st = r.read_pod(&m->max_outstanding_slot_leases); !st) return st;
  if (auto st = r.read_pod(&m->max_slot_size); !st) return st;
  return deser_bool(r, &m->notify_retirement);
}

inline KStatus serialize(ros::Writer& w, const CreatePublisherResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (auto st = w.write_pod(m.channel_id); !st) return st;
  if (auto st = w.write_pod(m.publisher_id); !st) return st;
  if (auto st = w.write_pod(m.ccb_fd_index); !st) return st;
  if (auto st = w.write_pod(m.bcb_fd_index); !st) return st;
  if (auto st = w.write_pod(m.pub_poll_fd_index); !st) return st;
  if (auto st = w.write_pod(m.pub_trigger_fd_index); !st) return st;
  if (auto st = w.write_pod_vec(m.sub_trigger_fd_indexes); !st) return st;
  if (auto st = w.write_pod(m.num_sub_updates); !st) return st;
  if (auto st = w.write_byte_vec(m.type); !st) return st;
  if (auto st = w.write_pod(m.retirement_fd_index); !st) return st;
  if (auto st = w.write_pod_vec(m.retirement_fd_indexes); !st) return st;
  return w.write_pod(m.num_slots);
}

inline KStatus deserialize(ros::Reader& r, CreatePublisherResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  if (auto st = r.read_pod(&m->channel_id); !st) return st;
  if (auto st = r.read_pod(&m->publisher_id); !st) return st;
  if (auto st = r.read_pod(&m->ccb_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->bcb_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->pub_poll_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->pub_trigger_fd_index); !st) return st;
  if (auto st = r.read_pod_vec(&m->sub_trigger_fd_indexes); !st) return st;
  if (auto st = r.read_pod(&m->num_sub_updates); !st) return st;
  if (auto st = r.read_byte_vec(&m->type); !st) return st;
  if (auto st = r.read_pod(&m->retirement_fd_index); !st) return st;
  if (auto st = r.read_pod_vec(&m->retirement_fd_indexes); !st) return st;
  return r.read_pod(&m->num_slots);
}

inline KStatus serialize(ros::Writer& w, const CreateSubscriberRequest& m) {
  if (auto st = w.write_string(m.channel_name); !st) return st;
  if (auto st = w.write_pod(m.subscriber_id); !st) return st;
  if (auto st = ser_bool(w, m.is_reliable); !st) return st;
  if (auto st = w.write_byte_vec(m.type); !st) return st;
  if (auto st = w.write_pod(m.max_active_messages); !st) return st;
  if (auto st = w.write_pod(m.max_subscribers); !st) return st;
  return ser_bool(w, m.is_local);
}

inline KStatus deserialize(ros::Reader& r, CreateSubscriberRequest* m) {
  if (auto st = r.read_string(&m->channel_name); !st) return st;
  if (auto st = r.read_pod(&m->subscriber_id); !st) return st;
  if (auto st = deser_bool(r, &m->is_reliable); !st) return st;
  if (auto st = r.read_byte_vec(&m->type); !st) return st;
  if (auto st = r.read_pod(&m->max_active_messages); !st) return st;
  if (auto st = r.read_pod(&m->max_subscribers); !st) return st;
  return deser_bool(r, &m->is_local);
}

inline KStatus serialize(ros::Writer& w, const CreateSubscriberResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (auto st = w.write_pod(m.channel_id); !st) return st;
  if (auto st = w.write_pod(m.subscriber_id); !st) return st;
  if (auto st = w.write_pod(m.ccb_fd_index); !st) return st;
  if (auto st = w.write_pod(m.bcb_fd_index); !st) return st;
  if (auto st = w.write_pod(m.trigger_fd_index); !st) return st;
  if (auto st = w.write_pod(m.poll_fd_index); !st) return st;
  if (auto st = w.write_pod(m.slot_size); !st) return st;
  if (auto st = w.write_pod(m.num_slots); !st) return st;
  if (auto st = w.write_pod_vec(m.reliable_pub_trigger_fd_indexes); !st)
    return st;
  if (auto st = w.write_pod(m.num_pub_updates); !st) return st;
  if (auto st = w.write_byte_vec(m.type); !st) return st;
  if (auto st = w.write_pod_vec(m.retirement_fd_indexes); !st) return st;
  if (auto st = w.write_pod(m.checksum_size); !st) return st;
  if (auto st = w.write_pod(m.metadata_size); !st) return st;
  return w.write_string(m.resolved_channel_name);
}

inline KStatus deserialize(ros::Reader& r, CreateSubscriberResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  if (auto st = r.read_pod(&m->channel_id); !st) return st;
  if (auto st = r.read_pod(&m->subscriber_id); !st) return st;
  if (auto st = r.read_pod(&m->ccb_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->bcb_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->trigger_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->poll_fd_index); !st) return st;
  if (auto st = r.read_pod(&m->slot_size); !st) return st;
  if (auto st = r.read_pod(&m->num_slots); !st) return st;
  if (auto st = r.read_pod_vec(&m->reliable_pub_trigger_fd_indexes); !st)
    return st;
  if (auto st = r.read_pod(&m->num_pub_updates); !st) return st;
  if (auto st = r.read_byte_vec(&m->type); !st) return st;
  if (auto st = r.read_pod_vec(&m->retirement_fd_indexes); !st) return st;
  if (auto st = r.read_pod(&m->checksum_size); !st) return st;
  if (auto st = r.read_pod(&m->metadata_size); !st) return st;
  return r.read_string(&m->resolved_channel_name);
}

inline KStatus serialize(ros::Writer& w, const GetTriggersRequest& m) {
  return w.write_string(m.channel_name);
}

inline KStatus deserialize(ros::Reader& r, GetTriggersRequest* m) {
  return r.read_string(&m->channel_name);
}

inline KStatus serialize(ros::Writer& w, const GetTriggersResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (auto st = w.write_pod_vec(m.reliable_pub_trigger_fd_indexes); !st)
    return st;
  if (auto st = w.write_pod_vec(m.sub_trigger_fd_indexes); !st) return st;
  return w.write_pod_vec(m.retirement_fd_indexes);
}

inline KStatus deserialize(ros::Reader& r, GetTriggersResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  if (auto st = r.read_pod_vec(&m->reliable_pub_trigger_fd_indexes); !st)
    return st;
  if (auto st = r.read_pod_vec(&m->sub_trigger_fd_indexes); !st) return st;
  return r.read_pod_vec(&m->retirement_fd_indexes);
}

inline KStatus serialize(ros::Writer& w, const RemovePublisherRequest& m) {
  if (auto st = w.write_string(m.channel_name); !st) return st;
  return w.write_pod(m.publisher_id);
}

inline KStatus deserialize(ros::Reader& r, RemovePublisherRequest* m) {
  if (auto st = r.read_string(&m->channel_name); !st) return st;
  return r.read_pod(&m->publisher_id);
}

inline KStatus serialize(ros::Writer& w, const RemovePublisherResponse& m) {
  return w.write_string(m.error);
}

inline KStatus deserialize(ros::Reader& r, RemovePublisherResponse* m) {
  return r.read_string(&m->error);
}

inline KStatus serialize(ros::Writer& w, const RemoveSubscriberRequest& m) {
  if (auto st = w.write_string(m.channel_name); !st) return st;
  return w.write_pod(m.subscriber_id);
}

inline KStatus deserialize(ros::Reader& r, RemoveSubscriberRequest* m) {
  if (auto st = r.read_string(&m->channel_name); !st) return st;
  return r.read_pod(&m->subscriber_id);
}

inline KStatus serialize(ros::Writer& w, const RemoveSubscriberResponse& m) {
  return w.write_string(m.error);
}

inline KStatus deserialize(ros::Reader& r, RemoveSubscriberResponse* m) {
  return r.read_string(&m->error);
}

inline KStatus serialize(ros::Writer& w, const ChannelInfo& m) {
  if (auto st = w.write_string(m.name); !st) return st;
  if (auto st = w.write_pod(m.slot_size); !st) return st;
  if (auto st = w.write_pod(m.num_slots); !st) return st;
  if (auto st = w.write_byte_vec(m.type); !st) return st;
  if (auto st = w.write_pod(m.num_pubs); !st) return st;
  if (auto st = w.write_pod(m.num_subs); !st) return st;
  if (auto st = ser_bool(w, m.is_reliable); !st) return st;
  return ser_bool(w, m.is_local);
}

inline KStatus deserialize(ros::Reader& r, ChannelInfo* m) {
  if (auto st = r.read_string(&m->name); !st) return st;
  if (auto st = r.read_pod(&m->slot_size); !st) return st;
  if (auto st = r.read_pod(&m->num_slots); !st) return st;
  if (auto st = r.read_byte_vec(&m->type); !st) return st;
  if (auto st = r.read_pod(&m->num_pubs); !st) return st;
  if (auto st = r.read_pod(&m->num_subs); !st) return st;
  if (auto st = deser_bool(r, &m->is_reliable); !st) return st;
  return deser_bool(r, &m->is_local);
}

inline KStatus serialize(ros::Writer& w, const GetChannelInfoRequest& m) {
  return w.write_string(m.channel_name);
}

inline KStatus deserialize(ros::Reader& r, GetChannelInfoRequest* m) {
  return r.read_string(&m->channel_name);
}

inline KStatus serialize(ros::Writer& w, const GetChannelInfoResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (m.channels.size() > 0xffffffffu) return kerr(KError::Inval);
  if (auto st = w.write_pod(static_cast<uint32_t>(m.channels.size())); !st)
    return st;
  for (const auto& c : m.channels) {
    if (auto st = serialize(w, c); !st) return st;
  }
  return kok();
}

inline KStatus deserialize(ros::Reader& r, GetChannelInfoResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  uint32_t n = 0;
  if (auto st = r.read_pod(&n); !st) return st;
  m->channels.resize(n);
  for (uint32_t i = 0; i < n; i++) {
    if (auto st = deserialize(r, &m->channels[i]); !st) return st;
  }
  return kok();
}

inline KStatus serialize(ros::Writer& w, const ChannelStats& m) {
  if (auto st = w.write_string(m.name); !st) return st;
  if (auto st = w.write_pod(m.total_bytes); !st) return st;
  if (auto st = w.write_pod(m.total_messages); !st) return st;
  if (auto st = w.write_pod(m.total_drops); !st) return st;
  if (auto st = w.write_pod(m.max_message_size); !st) return st;
  if (auto st = w.write_pod(m.num_pubs); !st) return st;
  return w.write_pod(m.num_subs);
}

inline KStatus deserialize(ros::Reader& r, ChannelStats* m) {
  if (auto st = r.read_string(&m->name); !st) return st;
  if (auto st = r.read_pod(&m->total_bytes); !st) return st;
  if (auto st = r.read_pod(&m->total_messages); !st) return st;
  if (auto st = r.read_pod(&m->total_drops); !st) return st;
  if (auto st = r.read_pod(&m->max_message_size); !st) return st;
  if (auto st = r.read_pod(&m->num_pubs); !st) return st;
  return r.read_pod(&m->num_subs);
}

inline KStatus serialize(ros::Writer& w, const GetChannelStatsRequest& m) {
  return w.write_string(m.channel_name);
}

inline KStatus deserialize(ros::Reader& r, GetChannelStatsRequest* m) {
  return r.read_string(&m->channel_name);
}

inline KStatus serialize(ros::Writer& w, const GetChannelStatsResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (m.channels.size() > 0xffffffffu) return kerr(KError::Inval);
  if (auto st = w.write_pod(static_cast<uint32_t>(m.channels.size())); !st)
    return st;
  for (const auto& c : m.channels) {
    if (auto st = serialize(w, c); !st) return st;
  }
  return kok();
}

inline KStatus deserialize(ros::Reader& r, GetChannelStatsResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  uint32_t n = 0;
  if (auto st = r.read_pod(&n); !st) return st;
  m->channels.resize(n);
  for (uint32_t i = 0; i < n; i++) {
    if (auto st = deserialize(r, &m->channels[i]); !st) return st;
  }
  return kok();
}

inline KStatus serialize(ros::Writer& w, const ResizeChannelRequest& m) {
  if (auto st = w.write_string(m.channel_name); !st) return st;
  return w.write_pod(m.new_slot_size);
}
inline KStatus deserialize(ros::Reader& r, ResizeChannelRequest* m) {
  if (auto st = r.read_string(&m->channel_name); !st) return st;
  return r.read_pod(&m->new_slot_size);
}
inline KStatus serialize(ros::Writer& w, const ResizeChannelResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (auto st = w.write_pod(m.slot_size); !st) return st;
  if (auto st = w.write_pod(m.num_buffers); !st) return st;
  if (auto st = w.write_pod(m.new_buffer_fd_index); !st) return st;
  return w.write_pod(m.buffer_index);
}
inline KStatus deserialize(ros::Reader& r, ResizeChannelResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  if (auto st = r.read_pod(&m->slot_size); !st) return st;
  if (auto st = r.read_pod(&m->num_buffers); !st) return st;
  if (auto st = r.read_pod(&m->new_buffer_fd_index); !st) return st;
  return r.read_pod(&m->buffer_index);
}

inline KStatus serialize(ros::Writer& w, const GetBuffersRequest& m) {
  return w.write_string(m.channel_name);
}
inline KStatus deserialize(ros::Reader& r, GetBuffersRequest* m) {
  return r.read_string(&m->channel_name);
}
inline KStatus serialize(ros::Writer& w, const GetBuffersResponse& m) {
  if (auto st = w.write_string(m.error); !st) return st;
  if (auto st = w.write_pod(m.slot_size); !st) return st;
  if (auto st = w.write_pod(m.num_buffers); !st) return st;
  return w.write_pod_vec(m.buffer_fd_indexes);
}
inline KStatus deserialize(ros::Reader& r, GetBuffersResponse* m) {
  if (auto st = r.read_string(&m->error); !st) return st;
  if (auto st = r.read_pod(&m->slot_size); !st) return st;
  if (auto st = r.read_pod(&m->num_buffers); !st) return st;
  return r.read_pod_vec(&m->buffer_fd_indexes);
}

inline KStatus serialize(ros::Writer& w, const Request& m) {
  if (auto st = w.write_pod(static_cast<uint32_t>(m.which)); !st) return st;
  switch (m.which) {
    case RequestKind::Init:
      return serialize(w, m.init);
    case RequestKind::CreatePublisher:
      return serialize(w, m.create_publisher);
    case RequestKind::CreateSubscriber:
      return serialize(w, m.create_subscriber);
    case RequestKind::GetTriggers:
      return serialize(w, m.get_triggers);
    case RequestKind::RemovePublisher:
      return serialize(w, m.remove_publisher);
    case RequestKind::RemoveSubscriber:
      return serialize(w, m.remove_subscriber);
    case RequestKind::GetChannelInfo:
      return serialize(w, m.get_channel_info);
    case RequestKind::GetChannelStats:
      return serialize(w, m.get_channel_stats);
    case RequestKind::ResizeChannel:
      return serialize(w, m.resize_channel);
    case RequestKind::GetBuffers:
      return serialize(w, m.get_buffers);
  }
  return kerr(KError::Inval);
}

inline KStatus deserialize(ros::Reader& r, Request* m) {
  uint32_t which = 0;
  if (auto st = r.read_pod(&which); !st) return st;
  m->which = static_cast<RequestKind>(which);
  switch (m->which) {
    case RequestKind::Init:
      return deserialize(r, &m->init);
    case RequestKind::CreatePublisher:
      return deserialize(r, &m->create_publisher);
    case RequestKind::CreateSubscriber:
      return deserialize(r, &m->create_subscriber);
    case RequestKind::GetTriggers:
      return deserialize(r, &m->get_triggers);
    case RequestKind::RemovePublisher:
      return deserialize(r, &m->remove_publisher);
    case RequestKind::RemoveSubscriber:
      return deserialize(r, &m->remove_subscriber);
    case RequestKind::GetChannelInfo:
      return deserialize(r, &m->get_channel_info);
    case RequestKind::GetChannelStats:
      return deserialize(r, &m->get_channel_stats);
    case RequestKind::ResizeChannel:
      return deserialize(r, &m->resize_channel);
    case RequestKind::GetBuffers:
      return deserialize(r, &m->get_buffers);
  }
  return kerr(KError::Inval);
}

inline KStatus serialize(ros::Writer& w, const Response& m) {
  if (auto st = w.write_pod(static_cast<uint32_t>(m.which)); !st) return st;
  switch (m.which) {
    case ResponseKind::Init:
      return serialize(w, m.init);
    case ResponseKind::CreatePublisher:
      return serialize(w, m.create_publisher);
    case ResponseKind::CreateSubscriber:
      return serialize(w, m.create_subscriber);
    case ResponseKind::GetTriggers:
      return serialize(w, m.get_triggers);
    case ResponseKind::RemovePublisher:
      return serialize(w, m.remove_publisher);
    case ResponseKind::RemoveSubscriber:
      return serialize(w, m.remove_subscriber);
    case ResponseKind::GetChannelInfo:
      return serialize(w, m.get_channel_info);
    case ResponseKind::GetChannelStats:
      return serialize(w, m.get_channel_stats);
    case ResponseKind::ResizeChannel:
      return serialize(w, m.resize_channel);
    case ResponseKind::GetBuffers:
      return serialize(w, m.get_buffers);
  }
  return kerr(KError::Inval);
}

inline KStatus deserialize(ros::Reader& r, Response* m) {
  uint32_t which = 0;
  if (auto st = r.read_pod(&which); !st) return st;
  m->which = static_cast<ResponseKind>(which);
  switch (m->which) {
    case ResponseKind::Init:
      return deserialize(r, &m->init);
    case ResponseKind::CreatePublisher:
      return deserialize(r, &m->create_publisher);
    case ResponseKind::CreateSubscriber:
      return deserialize(r, &m->create_subscriber);
    case ResponseKind::GetTriggers:
      return deserialize(r, &m->get_triggers);
    case ResponseKind::RemovePublisher:
      return deserialize(r, &m->remove_publisher);
    case ResponseKind::RemoveSubscriber:
      return deserialize(r, &m->remove_subscriber);
    case ResponseKind::GetChannelInfo:
      return deserialize(r, &m->get_channel_info);
    case ResponseKind::GetChannelStats:
      return deserialize(r, &m->get_channel_stats);
    case ResponseKind::ResizeChannel:
      return deserialize(r, &m->resize_channel);
    case ResponseKind::GetBuffers:
      return deserialize(r, &m->get_buffers);
  }
  return kerr(KError::Inval);
}

}  // namespace subspace
