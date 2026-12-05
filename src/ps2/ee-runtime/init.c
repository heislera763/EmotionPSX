/* The SDK's crt0 calls _init after libcglue and _fini before deinit.
 * Its linker script collects legacy MIPS constructor/destructor tables. */
typedef void (*callback)(void);
extern callback emotion_ctors_begin[], emotion_ctors_end[];
extern callback emotion_dtors_begin[], emotion_dtors_end[];

void _init(void)
{
    for (callback *p = emotion_ctors_end; p != emotion_ctors_begin; )
        (*--p)();
}

void _fini(void)
{
    static callback *next = emotion_dtors_begin;
    while (next != emotion_dtors_end) {
        callback run = *next++;
        run();
    }
}
