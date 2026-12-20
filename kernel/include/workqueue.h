#ifndef WORKQUEUE_H
#define WORKQUEUE_H

struct work_item {
    void (*fn)(void *arg);
    void *arg;
    struct work_item *next;
};

struct workqueue {
    struct work_item *head;
    struct work_item *tail;
};

void workqueue_init(struct workqueue *wq);
int  workqueue_submit(struct workqueue *wq, struct work_item *item);
struct workqueue *workqueue_system(void);

/* 启动系统 kworker 内核线程（在 scheduler_start 之前调用）。 */
void workqueue_start(void);

#endif
