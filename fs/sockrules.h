#ifndef FS_SOCKRULES_H
#define FS_SOCKRULES_H

// A simple firewall for sock_policy_hook (fs/sock.h), as the command line sets it (`ish -p RULES`): who the guest's programs
// may talk to, and who to them. An app has a hook of its own instead.
//
// RULES: separated by commas, each "+" (allowed) or "-" (refused), then the other side: "*" or an address, with "/BITS" for
// a network and ":PORT" for one port; an IPv6 address in brackets. The first that fits counts. None does: allowed.
//
//   -p '+127.0.0.0/8,+*:443,-*'       only HTTPS, and what runs here
//   -p '-10.0.0.0/8,-[fe80::]/10'     all but these networks
//
// 0, or _EINVAL with what could not be read in `wrong`. Once, before anything runs.
int sock_rules_set(const char *rules, const char **wrong);

#endif
