/* Deadline queue: order, push back, stop from any position. */
#include <assert.h>
#include <stdio.h>

#include "timer.h"

static void test_order(void)
{
    struct lb_timerq q = { .ms = 100 };
    struct lb_timer a = {0}, b = {0};
    assert(lb_timer_expired(&q, 1000) == NULL);
    lb_timer_start(&q, &a, 0);
    lb_timer_start(&q, &b, 10);
    assert(lb_timer_expired(&q, 99) == NULL);
    assert(lb_timer_expired(&q, 100) == &a);
    lb_timer_stop(&a);
    assert(lb_timer_expired(&q, 100) == NULL);
    assert(lb_timer_expired(&q, 110) == &b);
    printf("ok   the oldest expires first\n");
}

static void test_push_back(void)
{
    struct lb_timerq q = { .ms = 100 };
    struct lb_timer a = {0}, b = {0};
    lb_timer_start(&q, &a, 0);
    lb_timer_start(&q, &b, 10);
    lb_timer_start(&q, &a, 50);
    assert(q.head == &b && q.tail == &a);
    assert(a.at == 150);
    lb_timer_start(&q, &a, 60);     /* already the tail */
    assert(q.head == &b && q.tail == &a && a.at == 160);
    printf("ok   activity pushes the deadline back\n");
}

static void test_stop(void)
{
    struct lb_timerq q = { .ms = 100 }, other = { .ms = 5 };
    struct lb_timer t[3] = {0};
    for (int i = 0; i < 3; i++)
        lb_timer_start(&q, &t[i], i);
    lb_timer_stop(&t[1]);
    assert(q.head == &t[0] && q.tail == &t[2]);
    assert(t[0].next == &t[2] && t[2].prev == &t[0]);
    lb_timer_stop(&t[1]);           /* twice is fine */
    lb_timer_start(&other, &t[0], 0);
    assert(q.head == &t[2] && other.head == &t[0] && t[0].at == 5);
    lb_timer_stop(&t[2]);
    lb_timer_stop(&t[0]);
    assert(q.head == NULL && q.tail == NULL && other.head == NULL);
    printf("ok   stop, and move to another queue\n");
}

int main(void)
{
    test_order();
    test_push_back();
    test_stop();
    printf("all timer tests passed\n");
    return 0;
}
