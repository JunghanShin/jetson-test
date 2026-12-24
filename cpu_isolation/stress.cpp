// ============================================================================
// stress.cpp : 소수점 계산을 쉬지 않고 반복해서 CPU 를 최대한 소모하는 프로그램
//              어느 코어에서 돌지는 정하지 않는다. 리눅스 스케줄러가 알아서 배치한다.
//
// 사용법:  ./stress <스레드 수> <초>
//   예)    ./stress 16 10          -> 일꾼 16개가 10초 동안 계산
// ============================================================================
#include <chrono>     // std::chrono : 시간 다루기
#include <cmath>      // std::sin, std::sqrt : 수학 함수
#include <cstdio>     // printf
#include <cstdlib>    // atoi : 글자 "16" -> 숫자 16
#include <thread>     // std::thread : 스레드(동시에 일하는 일꾼)
#include <vector>     // std::vector : 배열

// 긴 이름에 붙인 별명. steady_clock 은 뒤로 가거나 튀지 않는 시계 (trigger 의 CLOCK_MONOTONIC 과 같은 성격)
using Clock = std::chrono::steady_clock;

// 일꾼 하나가 하는 일: end 시각이 될 때까지 계산만 반복한다.
// 중간에 sleep 이 없으므로, 일꾼 하나가 코어 하나를 100% 쓰려고 한다.
void worker(Clock::time_point end) {
    double x = 1.0;                             // double : 소수점 숫자
    while (Clock::now() < end) {
        // 시계를 매번 보면 계산보다 시계 보는 일이 많아지므로, 10000번 계산하고 한 번씩만 본다
        for (int i = 0; i < 10000; i++) {
            x = std::sqrt(x + i) + std::sin(x); // 앞의 결과를 다음 계산에 쓰므로 건너뛸 수 없다
        }
    }
    // 결과를 아무 데도 안 쓰면 컴파일러가 "필요 없는 계산"이라며 지울 수 있다.
    // volatile 변수에 저장하면 "꼭 필요한 값"으로 취급해서 계산이 남는다.
    volatile double result = x;
    (void)result;                               // "일부러 안 쓰는 변수"라는 표시 (컴파일 경고 방지)
}

int main(int argc, char** argv) {
    if (argc != 3 || atoi(argv[1]) < 1 || atoi(argv[2]) < 1) {
        fprintf(stderr, "사용법: %s <스레드 수> <초>\n", argv[0]);
        return 1;                               // 0 이 아니면 실패라는 약속
    }
    const int thread_count = atoi(argv[1]);
    const int seconds      = atoi(argv[2]);

    // 끝낼 시각을 한 번만 정해서 모든 일꾼에게 똑같이 알려준다
    const Clock::time_point end = Clock::now() + std::chrono::seconds(seconds);

    printf("부하 시작: 스레드 %d개, %d초\n", thread_count, seconds);
    fflush(stdout);                             // 모아두지 말고 바로 화면에 표시

    std::vector<std::thread> threads;           // 일꾼 명단
    for (int i = 0; i < thread_count; i++) {
        threads.emplace_back(worker, end);      // 일꾼을 만들어 명단에 추가. 만드는 즉시 worker(end) 가 시작된다
    }
    for (std::thread& t : threads) {            // 명단의 일꾼을 하나씩 꺼내서 (& : 복사하지 않고 원본을 가리킴)
        t.join();                               // 일이 끝날 때까지 기다린다
    }

    printf("부하 종료\n");
    return 0;
}
