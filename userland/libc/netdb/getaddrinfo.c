// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <error.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <tb/sv.h>
#include <unistd.h>

// How long getaddrinfo() waits for the DNS server to answer.
#define DNS_REPLY_TIMEOUT_MS 5000

static bool sb_add_domain_label(struct sb *ctx, struct sv label) {
  if (label.length >= 64) {
    return false;
  }
  uint8_t ll = label.length;
  sb_append_buffer(ctx, &ll, sizeof(uint8_t));
  sb_append_sv(ctx, label);
  return true;
}

static bool send_domain_request(int sockfd, const char *dns_addr,
                                uint16_t dns_port, const char *domain,
                                uint16_t id) {
#define TRY_BOOL(result)                                                       \
  if (!(result))                                                               \
    return false;

  char message[512];
  memset(message, 0, sizeof(message));
  struct sb ctx;
  sb_init_buffer(&ctx, message, sizeof(message));

  uint16_t flags = htons(0x0100);
  uint16_t qdcount = htons(1);
  uint16_t ancount = htons(0);
  uint16_t nscount = htons(0);
  uint16_t arcount = htons(0);

  id = htons(id);
  TRY_BOOL(sb_append_buffer(&ctx, &id, sizeof(uint16_t)));
  TRY_BOOL(sb_append_buffer(&ctx, &flags, sizeof(uint16_t)));
  TRY_BOOL(sb_append_buffer(&ctx, &qdcount, sizeof(uint16_t)));
  TRY_BOOL(sb_append_buffer(&ctx, &ancount, sizeof(uint16_t)));
  TRY_BOOL(sb_append_buffer(&ctx, &nscount, sizeof(uint16_t)));
  TRY_BOOL(sb_append_buffer(&ctx, &arcount, sizeof(uint16_t)));

  struct sv labels = C_TO_SV(domain);
  for (; !sv_isempty(labels);) {
    struct sv label = sv_split_delim(labels, &labels, '.');
    TRY_BOOL(sb_add_domain_label(&ctx, label));
  }

  TRY_BOOL(sb_add_domain_label(&ctx, C_TO_SV("")));

  uint16_t query_type = htons(1); // A type
  TRY_BOOL(sb_append_buffer(&ctx, &query_type, sizeof(uint16_t)));

  uint16_t q_class = htons(1); // IN
  TRY_BOOL(sb_append_buffer(&ctx, &q_class, sizeof(uint16_t)));

  struct sockaddr_in servaddr;
  memset(&servaddr, 0, sizeof(servaddr));
  servaddr.sin_port = htons(dns_port);
  servaddr.sin_family = AF_INET;

  if (1 != inet_pton(AF_INET, dns_addr, &servaddr.sin_addr.s_addr)) {
    return false;
  }

  socklen_t len = sizeof(servaddr);
  if (-1 == sendto(sockfd, (char *)message, sv_length(SB_TO_SV(ctx)), 0,
                   (struct sockaddr *)&servaddr, len)) {
    return false;
  }
  return true;
}

static uint16_t service_to_port(const char *service) {
  if (!service) {
    return 0;
  }
  int is_number = 0;
  for (int i = 0; service[i]; i++) {
    if (isdigit(service[i])) {
      is_number = 1;
    }
  }
  if (is_number) {
    return htons(atoi(service));
  }

#define SERVICE(_name, _port)                                                  \
  if (0 == strcmp(_name, service)) {                                           \
    return htons(_port);                                                       \
  }
  SERVICE("http", 80)
  SERVICE("https", 443)
#undef SERVICE
  return 0;
}

int getaddrinfo(const char *restrict node, const char *restrict service,
                const struct addrinfo *restrict hints,
                struct addrinfo **restrict res) {
  struct addrinfo *head = NULL;
  if (!node && !service) {
    return EAI_NONAME;
  }

  uint16_t port = 0;
  if (service) {
    port = service_to_port(service);
    if (0 == port) {
      return EAI_SERVICE;
    }
  }

  struct addrinfo _hints = {0};
  if (!hints) {
    _hints.ai_family = AF_UNSPEC;
    hints = &_hints;
  }

  int family = hints->ai_family;
  if (AF_UNSPEC == family) {
    family = AF_INET;
  }
  if (!node) {
    if (AF_INET == family) {
      node = "0.0.0.0";
    } else if (AF_INET6 == family) {
      node = "::";
    }
  }
  if (0 == strcmp(node, "localhost")) {
    if (AF_INET == family) {
      node = "127.0.0.1";
    } else if (AF_INET6 == family) {
      node = "::1";
    }
  }

  if (AF_INET == family) {
    uint32_t dst;
    if (1 == inet_pton(family, node, &dst)) {
      struct addrinfo *new_entry = calloc(1, sizeof(struct addrinfo));
      if (!new_entry) {
        return EAI_MEMORY;
      }
      struct sockaddr_in *sa = calloc(1, sizeof(struct sockaddr_in));
      if (!sa) {
        free(new_entry);
        return EAI_MEMORY;
      }
      new_entry->ai_addr = (struct sockaddr *)sa;
      new_entry->ai_family = AF_INET;
      sa->sin_addr.s_addr = dst;
      sa->sin_port = service_to_port(service);
      sa->sin_family = AF_INET;
      new_entry->ai_addrlen = sizeof(*sa);
      new_entry->ai_next = head;
      head = new_entry;
      goto success;
    }
  } else if (AF_INET6 == family) {
    char dst[128 / 8];
    inet_pton(family, node, dst);
    // TODO
    return EAI_FAIL;
  }

  if (AF_INET != family) {
    // Only ipv4 is supported
    return EAI_FAIL;
  }

  int sockfd = socket(AF_INET, SOCK_DGRAM, 0);
  if (-1 == sockfd) {
    return EAI_AGAIN;
  }

  uint16_t id;
  randomfill(&id, sizeof(id));

  bool worked = false;
  worked |= send_domain_request(sockfd, "10.0.2.3", 53, node, id);

  if (!worked) {
    close(sockfd);
    return EAI_FAIL;
  }

  char _buffer[512];
  size_t rc;
  err_t e = sa_recvfrom(sockfd, _buffer, sizeof(_buffer), NULL, NULL,
                        DNS_REPLY_TIMEOUT_MS, &rc);
  close(sockfd);
  if (ERROR_TIMEOUT == e) {
    return EAI_AGAIN;
  }
  if (ERROR_SUCCESS != e) {
    return EAI_FAIL;
  }
  struct sv buffer = sv_init(_buffer, rc);
  struct sv data = buffer;

#define SV_READ(var)                                                           \
  if (!sv_read(buffer, &buffer, var, sizeof(*var))) {                          \
    return EAI_FAIL;                                                           \
  }

  uint16_t incoming_id;
  SV_READ(&incoming_id);
  incoming_id = ntohs(incoming_id);

  uint16_t flags;
  SV_READ(&flags);
  flags = ntohs(flags);

  uint16_t qcount;
  SV_READ(&qcount);
  qcount = ntohs(qcount);

  uint16_t ancount;
  SV_READ(&ancount);
  ancount = ntohs(ancount);

  uint16_t ath_rrs;
  SV_READ(&ath_rrs);
  ath_rrs = ntohs(ath_rrs);

  uint16_t ad_rrs;
  SV_READ(&ad_rrs);
  ad_rrs = ntohs(ad_rrs);

  if (incoming_id != id) {
    return EAI_FAIL;
  }

  if (!(flags & (1 << 15))) { // QR
    return EAI_FAIL;
  }
  if (0 != (flags & 0x1F)) { // Error field
    return EAI_AGAIN;
  }

  if (1 != qcount) {
    return EAI_FAIL;
  }

  if (0 == ancount) {
    return EAI_NONAME; // TODO: Check if this is correct
  }

  for (size_t i = 0; i < qcount; i++) {
    for (;;) {
      uint8_t length;
      if (!sv_read(buffer, &buffer, &length, sizeof(uint8_t))) {
        goto handle_error;
      }
      if (0 == length) {
        break;
      }
      uint8_t name[63];
      if (sizeof(name) < length) {
        goto handle_error;
      }
      if (!sv_read(buffer, &buffer, name, length)) {
        goto handle_error;
      }
    }

    (void)sv_take(buffer, &buffer, sizeof(uint16_t)); // qtype
    (void)sv_take(buffer, &buffer, sizeof(uint16_t)); // qclass
  }

  for (size_t i = 0; i < ancount; i++) {
    if (0 == sv_length(buffer)) {
      break;
    }
    uint8_t length;
    if (!sv_read(buffer, NULL, &length, sizeof(uint8_t))) {
      goto handle_error;
    }

    bool compressed = false;
    struct sv name = buffer;
    if (length & 0xc0) {
      (void)sv_take(buffer, &buffer, sizeof(length));
      uint8_t offset;
      if (!sv_read(buffer, &buffer, &offset, sizeof(uint8_t))) {
        goto handle_error;
      }

      (void)sv_take(data, &name, offset);
      compressed = true;
    }

    // Get the owner name
    for (;;) {
      uint8_t length;
      if (!sv_read(name, &name, &length, sizeof(uint8_t))) {
        goto handle_error;
      }
      if (!compressed) {
        (void)sv_take(buffer, &buffer, sizeof(uint8_t));
      }
      if (0 == length) {
        break;
      }
      uint8_t n[64];
      if (!sv_read(name, &name, n, length)) {
        goto handle_error;
      }
      if (!compressed) {
        (void)sv_take(buffer, &buffer, length);
      }
    }

    uint16_t type;
    SV_READ(&type);
    type = ntohs(type);
    uint16_t class;
    SV_READ(&class);
    class = ntohs(class);
    uint32_t ttl;
    SV_READ(&ttl);
    ttl = ntohl(ttl);
    uint16_t rdlength;
    SV_READ(&rdlength);
    rdlength = ntohs(rdlength);

    struct sv rddata = sv_take(buffer, &buffer, rdlength);
    if (4 == rdlength) {
      uint32_t ip;
      sa_assert_check(sv_read(rddata, NULL, &ip, sizeof(uint32_t)));

      struct addrinfo *new_entry = calloc(1, sizeof(struct addrinfo));
      if (!new_entry) {
        return EAI_MEMORY;
      }
      struct sockaddr_in *sa = calloc(1, sizeof(struct sockaddr_in));
      if (!sa) {
        free(new_entry);
        return EAI_MEMORY;
      }
      new_entry->ai_addr = (struct sockaddr *)sa;
      new_entry->ai_family = AF_INET;
      new_entry->ai_addrlen = sizeof(*sa);
      sa->sin_addr.s_addr = ip;
      sa->sin_port = port;

      sa->sin_family = AF_INET;
      new_entry->ai_next = head;
      head = new_entry;
    }
  }

success:
  if (res) {
    *res = head;
  }
  return 0;
handle_error:
  return EAI_FAIL;
}
