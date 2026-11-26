#ifndef MAGICLAPSE_GUI_MAILBOX_H
#define MAGICLAPSE_GUI_MAILBOX_H
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* A second producer may publish to the stock one-slot mailbox only if empty.
   A rear-screen or physical-shutter command already waiting must win. */
static int ml_publish_if_empty(const char *path,const char *command,size_t len) {
    char tmp[320];
    int n=snprintf(tmp,sizeof(tmp),"%s.front.XXXXXX",path);
    if(n<0 || (size_t)n>=sizeof(tmp))return 0;
    int fd=mkstemp(tmp);
    if(fd<0)return 0;
    ssize_t written=write(fd,command,len);
    int closed=close(fd);
    int published=written==(ssize_t)len && !closed && !link(tmp,path);
    (void)unlink(tmp);
    return published;
}
#endif
