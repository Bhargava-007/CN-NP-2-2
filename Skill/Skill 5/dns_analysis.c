#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <netdb.h>
#include <time.h>
#include <sys/socket.h>
#include <arpa/inet.h>

#define MAX_HOST 256

double elapsed_ms(struct timespec start, struct timespec end) {
    return (end.tv_sec - start.tv_sec) * 1000.0 +
           (end.tv_nsec - start.tv_nsec) / 1000000.0;
}

int resolve_dns(const char *hostname) {
    struct addrinfo hints, *result;
    struct timespec start, end;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int status = getaddrinfo(hostname, NULL, &hints, &result);
    clock_gettime(CLOCK_MONOTONIC, &end);
    if (status != 0) {
        printf("DNS resolution failed: %s\n", gai_strerror(status));
        return -1;
    }
    printf("DNS lookup time: %.3f ms\n", elapsed_ms(start, end));
    printf("Resolved IP address(es):\n");
    for (struct addrinfo *p = result; p != NULL; p = p->ai_next) {
        char ip[INET6_ADDRSTRLEN];
        void *addr;
        if (p->ai_family == AF_INET) {
            addr = &((struct sockaddr_in *)p->ai_addr)->sin_addr;
        } else if (p->ai_family == AF_INET6) {
            addr = &((struct sockaddr_in6 *)p->ai_addr)->sin6_addr;
        } else {
            continue;
        }
        if (inet_ntop(p->ai_family, addr, ip, sizeof(ip))) {
            printf("%s\n", ip);
        }
    }
    freeaddrinfo(result);
    return 0;
}

int main() {
    char hostname[MAX_HOST];
    printf("Enter domain name: ");
    scanf("%255s", hostname);
    printf("\n--- First DNS Lookup ---\n");
    resolve_dns(hostname);
    printf("\n--- Second DNS Lookup ---\n");
    resolve_dns(hostname);
    printf("\n--- Third DNS Lookup ---\n");
    resolve_dns(hostname);
    return 0;
}
