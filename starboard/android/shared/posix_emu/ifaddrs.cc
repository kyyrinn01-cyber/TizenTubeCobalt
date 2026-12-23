// Copyright 2026 The Cobalt Authors. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// getifaddrs() for API < 24, over NETLINK_ROUTE. IPv4 and IPv6 only: unlike
// bionic, it returns no AF_PACKET entries.

#include <ifaddrs.h>

#if __ANDROID_API__ < 24

#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

struct Entry {
  struct ifaddrs ifa;  // Must be first: freeifaddrs() frees this pointer.
  char name[IFNAMSIZ];
  sockaddr_storage addr, mask, broad;
};

void SetAddress(sockaddr_storage* out, int family, const void* data, int index) {
  out->ss_family = family;
  if (family == AF_INET) {
    memcpy(&reinterpret_cast<sockaddr_in*>(out)->sin_addr, data, 4);
  } else {
    sockaddr_in6* in6 = reinterpret_cast<sockaddr_in6*>(out);
    memcpy(&in6->sin6_addr, data, 16);
    if (IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr)) {
      in6->sin6_scope_id = index;
    }
  }
}

// Returns null for messages to skip; sets *failed on allocation failure.
Entry* MakeEntry(const nlmsghdr* msg, int ioctl_fd, bool* failed) {
  const ifaddrmsg* info = static_cast<const ifaddrmsg*>(NLMSG_DATA(msg));
  const int family = info->ifa_family;
  if (family != AF_INET && family != AF_INET6) {
    return nullptr;
  }
  const size_t size = family == AF_INET ? 4 : 16;
  const void* address = nullptr;
  const void* local = nullptr;
  const void* broadcast = nullptr;
  const char* label = nullptr;
  int length = IFA_PAYLOAD(msg);
  for (const rtattr* a = IFA_RTA(info); RTA_OK(a, length);
       a = RTA_NEXT(a, length)) {
    const bool sized = RTA_PAYLOAD(a) >= size;
    if (a->rta_type == IFA_ADDRESS && sized) address = RTA_DATA(a);
    if (a->rta_type == IFA_LOCAL && sized) local = RTA_DATA(a);
    if (a->rta_type == IFA_BROADCAST && sized) broadcast = RTA_DATA(a);
    if (a->rta_type == IFA_LABEL) label = static_cast<const char*>(RTA_DATA(a));
  }
  // On point-to-point links IFA_LOCAL is ours and IFA_ADDRESS is the peer.
  const void* own = local ? local : address;
  if (!own) {
    return nullptr;
  }
  Entry* e = static_cast<Entry*>(calloc(1, sizeof(Entry)));
  if (!e) {
    *failed = true;
    return nullptr;
  }
  if (label) {
    strncpy(e->name, label, IFNAMSIZ - 1);
  } else if (!if_indextoname(info->ifa_index, e->name)) {
    free(e);
    return nullptr;
  }
  e->ifa.ifa_name = e->name;

  ifreq request = {};
  memcpy(request.ifr_name, e->name, IFNAMSIZ);
  if (ioctl(ioctl_fd, SIOCGIFFLAGS, &request) == 0) {
    e->ifa.ifa_flags = static_cast<unsigned short>(request.ifr_flags);
  }

  SetAddress(&e->addr, family, own, info->ifa_index);
  e->ifa.ifa_addr = reinterpret_cast<sockaddr*>(&e->addr);

  unsigned char mask[16] = {};
  for (unsigned i = 0; i < info->ifa_prefixlen && i < size * 8; ++i) {
    mask[i / 8] |= 0x80 >> (i % 8);
  }
  SetAddress(&e->mask, family, mask, 0);
  e->ifa.ifa_netmask = reinterpret_cast<sockaddr*>(&e->mask);

  const void* other = nullptr;
  if (e->ifa.ifa_flags & IFF_POINTOPOINT) {
    other = address;
  } else if (e->ifa.ifa_flags & IFF_BROADCAST) {
    other = broadcast;
  }
  if (other) {
    SetAddress(&e->broad, family, other, info->ifa_index);
    e->ifa.ifa_broadaddr = reinterpret_cast<sockaddr*>(&e->broad);
  }
  return e;
}

int Dump(int fd, int ioctl_fd, ifaddrs** head) {
  struct {
    nlmsghdr header;
    ifaddrmsg body;
  } request = {};
  request.header.nlmsg_len = NLMSG_LENGTH(sizeof(request.body));
  request.header.nlmsg_type = RTM_GETADDR;
  request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
  if (send(fd, &request, request.header.nlmsg_len, 0) < 0) {
    return -1;
  }
  ifaddrs** tail = head;
  alignas(nlmsghdr) char buffer[16384];
  for (;;) {
    ssize_t received = recv(fd, buffer, sizeof(buffer), 0);
    if (received < 0 && errno == EINTR) continue;
    if (received <= 0) return -1;
    int length = static_cast<int>(received);
    for (nlmsghdr* m = reinterpret_cast<nlmsghdr*>(buffer);
         NLMSG_OK(m, length); m = NLMSG_NEXT(m, length)) {
      if (m->nlmsg_type == NLMSG_DONE) return 0;
      if (m->nlmsg_type == NLMSG_ERROR) return -1;
      if (m->nlmsg_type != RTM_NEWADDR) continue;
      bool failed = false;
      Entry* e = MakeEntry(m, ioctl_fd, &failed);
      if (failed) return -1;
      if (e) {
        *tail = &e->ifa;
        tail = &e->ifa.ifa_next;
      }
    }
  }
}

}  // namespace

extern "C" void freeifaddrs(struct ifaddrs* ifa) {
  while (ifa) {
    struct ifaddrs* next = ifa->ifa_next;
    free(ifa);
    ifa = next;
  }
}

extern "C" int getifaddrs(struct ifaddrs** ifap) {
  *ifap = nullptr;
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (fd < 0) return -1;
  int ioctl_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  int result = ioctl_fd < 0 ? -1 : Dump(fd, ioctl_fd, ifap);
  int saved = errno;
  if (ioctl_fd >= 0) close(ioctl_fd);
  close(fd);
  if (result != 0) {
    freeifaddrs(*ifap);
    *ifap = nullptr;
  }
  errno = saved;
  return result;
}

#endif  // __ANDROID_API__ < 24
