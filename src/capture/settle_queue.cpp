// SPDX-License-Identifier: GPL-3.0-or-later
#include "capture/settle_queue.h"

namespace urdp {

SettleQueue::Actions SettleQueue::arrive(void* buf, uint64_t due_ns, uint64_t now_ns)
{
    Actions a;
    if (!buf)
        return a;
    if (due_ns <= now_ns) {
        // settled already: it goes, older ones are not needed
        a.use = buf;
        for (Slot* s : {&pending_, &newest_})
            if (s->buf) {
                a.give_back.push_back(s->buf);
                *s = Slot{};
            }
        return a;
    }
    if (pending_.buf && pending_.due_ns <= now_ns) {
        // its timer has not run yet: it goes now (the newest, if settled)
        a = fire(now_ns);
        Actions b = arrive(buf, due_ns, now_ns);
        a.give_back.insert(a.give_back.end(), b.give_back.begin(), b.give_back.end());
        if (b.use) {
            if (a.use)
                a.give_back.push_back(a.use);
            a.use = b.use;
        }
        a.timer_ns = b.timer_ns ? b.timer_ns : a.timer_ns;
        return a;
    }
    if (!pending_.buf) {
        pending_ = Slot{buf, due_ns};
        a.timer_ns = due_ns;
        return a;
    }
    if (newest_.buf)
        a.give_back.push_back(newest_.buf);
    newest_ = Slot{buf, due_ns};
    return a;  // the timer stays set for the pending one
}

SettleQueue::Actions SettleQueue::fire(uint64_t now_ns)
{
    Actions a;
    if (!pending_.buf) {
        if (newest_.buf) {  // its pending one was removed
            pending_ = newest_;
            newest_ = Slot{};
        } else {
            return a;
        }
    }
    if (pending_.due_ns > now_ns) {
        a.timer_ns = pending_.due_ns;  // early (or moved up): again then
        return a;
    }
    if (newest_.buf && newest_.due_ns <= now_ns) {
        a.use = newest_.buf;
        a.give_back.push_back(pending_.buf);
        pending_ = newest_ = Slot{};
        return a;
    }
    a.use = pending_.buf;
    pending_ = newest_;
    newest_ = Slot{};
    if (pending_.buf)
        a.timer_ns = pending_.due_ns;
    return a;
}

void SettleQueue::remove(void* buf)
{
    if (!buf)
        return;
    if (newest_.buf == buf)
        newest_ = Slot{};
    if (pending_.buf == buf) {
        pending_ = newest_;
        newest_ = Slot{};
    }
}

std::vector<void*> SettleQueue::clear()
{
    std::vector<void*> v;
    for (Slot* s : {&pending_, &newest_})
        if (s->buf) {
            v.push_back(s->buf);
            *s = Slot{};
        }
    return v;
}

}  // namespace urdp
