// ============================================================================
// trigger.cpp : 일정 간격마다 깨어나 "예정 시각, 실제 시각, 차이"를 출력한다. 하는 일은 이것뿐.
//               코어 고정, isolation, 부하, 합격 판정은 run_test 가 맡는다.
//
// 사용법:  ./trigger <간격 ms> <측정 초>
//   예)    ./trigger 10 5          -> 10ms 간격으로 5초
// 출력:    한 줄에 "예정 시각  실제 시각  차이(ms)"
//          10:38:21.010000 10:38:21.011560 1.560   -> 1.560ms 늦게 깨어났다는 뜻
// ============================================================================
#include <sys/prctl.h>   // prctl : 타이머 여유 시간 설정
#include <time.h>        // clock_gettime, clock_nanosleep : 시간 읽기, 잠자기
#include <cstdint>       // int64_t : 64비트 정수
#include <cstdio>        // printf
#include <cstdlib>       // atoi : 글자 "10" -> 숫자 10

// 시간은 전부 나노초(ns) 정수로 다룬다. 숫자 사이의 ' 는 자릿수 구분용
const int64_t NS_PER_MS  = 1'000'000;
const int64_t NS_PER_SEC = 1'000'000'000;

// 시계가 가리키는 현재 시각(ns)
//   CLOCK_MONOTONIC : 뒤로 가거나 튀지 않는 시계. 지연을 잴 때는 반드시 이것을 쓴다
//   CLOCK_REALTIME  : 우리가 보는 벽시계(10시 38분...). 시간 동기화로 튈 수 있어 화면 표시에만 쓴다
int64_t now_ns(clockid_t clock) {
    timespec t;                            // 초(tv_sec)와 나노초(tv_nsec)로 나뉜 구조체
    clock_gettime(clock, &t);              // &t : t 의 주소를 넘겨 함수가 값을 채우게 한다
    return t.tv_sec * NS_PER_SEC + t.tv_nsec;
}

// 벽시계 시각(ns)을 "10:38:21.011560" 모양으로 text 에 적는다. 소수점 아래는 100만분의 1초(us)까지
void format_time(int64_t wall_ns, char* text, size_t size) {
    time_t seconds = wall_ns / NS_PER_SEC;
    tm local;                              // 시, 분, 초로 나뉜 구조체
    localtime_r(&seconds, &local);         // 우리나라 시간으로 바꾼다
    snprintf(text, size, "%02d:%02d:%02d.%06d", local.tm_hour, local.tm_min, local.tm_sec,
             (int)(wall_ns % NS_PER_SEC / 1000));
}

// target 시각까지 잔다. "10ms 동안"이 아니라 "이 시각에" 깨우므로 오차가 누적되지 않는다
void sleep_until(int64_t target) {
    timespec t;
    t.tv_sec  = target / NS_PER_SEC;       // 몫 = 초
    t.tv_nsec = target % NS_PER_SEC;       // 나머지 = 나노초
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr) != 0) {}  // 일찍 깨면 다시 잔다
}

int main(int argc, char** argv) {
    if (argc != 3 || atoi(argv[1]) < 1 || atoi(argv[2]) < 1) {
        fprintf(stderr, "사용법: %s <간격 ms> <측정 초>\n", argv[0]);
        return 1;                          // 0 이 아니면 실패라는 약속
    }
    const int64_t interval = atoi(argv[1]) * NS_PER_MS;
    const int64_t count    = atoi(argv[2]) * NS_PER_SEC / interval;   // 트리거 횟수

    prctl(PR_SET_TIMERSLACK, 1);           // 절전용 타이머 여유(기본 약 50us)를 1ns 로 줄인다

    // 두 시계의 차이. 지연은 MONOTONIC 으로 재고, 화면에 보여줄 때만 이 값을 더해 벽시계로 바꾼다
    const int64_t to_wall = now_ns(CLOCK_REALTIME) - now_ns(CLOCK_MONOTONIC);

    // 벽시계가 간격의 배수가 되는 때를 시작점으로 잡는다. 예정 시각이 .010000 .020000 처럼 보기 좋게 떨어진다
    int64_t start = now_ns(CLOCK_MONOTONIC);
    start += interval - (start + to_wall) % interval;

    for (int64_t i = 0; i < count; i++) {
        int64_t planned = start + (i + 1) * interval;   // 예정 시각: 시작 + 10, 20, 30 ...
        sleep_until(planned);
        int64_t actual = now_ns(CLOCK_MONOTONIC);       // 실제 시각: 깨어나자마자 바로 읽는다

        // 시각을 다 잰 뒤에 출력하므로 출력 시간은 이번 값에 섞이지 않는다.
        // 다음 예정 시각도 이미 정해져 있어서, 출력이 10ms 안에 끝나면 다음 값에도 영향이 없다
        char planned_text[32], actual_text[32];
        format_time(planned + to_wall, planned_text, sizeof(planned_text));
        format_time(actual + to_wall, actual_text, sizeof(actual_text));
        printf("%s %s %.3f\n", planned_text, actual_text, (double)(actual - planned) / NS_PER_MS);
        fflush(stdout);                                 // 모아두지 말고 바로 내보낸다
    }
    return 0;
}
