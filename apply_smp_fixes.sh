#!/bin/bash
set -e

echo "🚀 Начинаем применение SMP-исправлений..."

# 1. Создаем include/spinlock.h
echo "[1/4] Создаем include/spinlock.h..."
cat << 'SPINLOCK_EOF' > include/spinlock.h
#ifndef BRAINIX_SPINLOCK_H
#define BRAINIX_SPINLOCK_H

#include <stdint.h>

typedef struct {
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INIT { 0 }

static inline void spinlock_init(spinlock_t *lock) {
    lock->locked = 0;
}

static inline void spinlock_lock(spinlock_t *lock) {
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE) != 0) {
        __asm__ volatile("wfe" ::: "memory");
    }
}

static inline void spinlock_unlock(spinlock_t *lock) {
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    __asm__ volatile("sev" ::: "memory");
}

#endif // BRAINIX_SPINLOCK_H
SPINLOCK_EOF

# 2. Правим src/task.c (атомарный ID)
echo "[2/4] Делаем генерацию Task ID атомарной..."
# macOS sed требует '' после -i
sed -i '' 's/t->id         = g_next_id++;/t->id         = __atomic_add_fetch(\&g_next_id, 1, __ATOMIC_RELAXED);/' src/task.c

# 3. Используем Python для безопасной модификации C-файлов (избегаем хрупких sed-регулярок)
echo "[3/4] Модифицируем src/physmem.c и src/task.c..."
python3 << 'PYEOF'
import re

# --- Правим src/physmem.c ---
with open('src/physmem.c', 'r') as f:
    lines = f.readlines()

new_lines = []
in_alloc_page = False
in_free_page = False
added_lock_free = False

for i, line in enumerate(lines):
    new_lines.append(line)
    
    # Добавляем include и переменную после mmu.h
    if '#include "mmu.h"' in line and '#include "spinlock.h"' not in ''.join(lines[max(0,i-5):i]):
        new_lines.append('#include "spinlock.h"\n')
        new_lines.append('\n')
        new_lines.append('static spinlock_t phys_lock = SPINLOCK_INIT;\n')
        
    if 'void *phys_alloc_page(void) {' in line:
        in_alloc_page = True
        new_lines.append('    spinlock_lock(&phys_lock);\n')
        
    if in_alloc_page and 'return PA_TO_KVA(pa);' in line:
        new_lines.append('        spinlock_unlock(&phys_lock);\n')
        
    if in_alloc_page and line.strip() == 'return 0;' and 'g_total_pages' in ''.join(lines[max(0,i-10):i]):
        new_lines.append('    spinlock_unlock(&phys_lock);\n')
        in_alloc_page = False

    if 'void phys_free_page(void *kva) {' in line:
        in_free_page = True
        
    if in_free_page and 'uint64_t idx = g_banks[b].first_page + off;' in line:
        new_lines.append('\n    spinlock_lock(&phys_lock);\n')
        added_lock_free = True
        
    if in_free_page and added_lock_free and line.strip() == '}' and 'bm_clear(idx);' in ''.join(lines[max(0,i-3):i]):
        new_lines.append('    spinlock_unlock(&phys_lock);\n')
        in_free_page = False
        added_lock_free = False

with open('src/physmem.c', 'w') as f:
    f.writelines(new_lines)

# --- Правим src/task.c (task_fork_clone) ---
with open('src/task.c', 'r') as f:
    content = f.read()

new_func = '''task_t *task_fork_clone(task_t *parent, uint64_t new_l0, uint16_t new_asid,
                       uint64_t parent_frame_sp)
{
    if (!parent) return 0;

    task_t *child = (task_t *)kmalloc(sizeof(task_t));
    if (!child) return 0;

    // 1. Чистая инициализация (никаких memcpy всей структуры!)
    for (uint64_t i = 0; i < sizeof(task_t); i++) ((uint8_t *)child)[i] = 0;
    
    uint64_t kpages = (TASK_STACK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
    uint8_t *kstack = (uint8_t *)phys_alloc_pages(kpages);
    if (!kstack) { kfree(child); return 0; }

    child->cred = cred_copy(parent->cred);
    if (!child->cred) {
        for (uint64_t i = 0; i < kpages; i++) phys_free_page(kstack + i * PAGE_SIZE);
        kfree(child);
        return 0;
    }

    // 2. Явное копирование только нужных полей
    child->id         = __atomic_add_fetch(&g_next_id, 1, __ATOMIC_RELAXED);
    child->state      = TASK_READY;
    child->next       = 0;
    child->kstack_base = (uint64_t)kstack;
    child->ttbr0_pa   = new_l0;
    child->asid       = new_asid;
    child->parent_id  = parent->id;
    child->exit_code  = 0;
    child->heap_end   = parent->heap_end;
    child->to_window  = parent->to_window;
    child->console_server = 0; // Сбрасываем роли, наследовать их опасно
    child->vfs_backend = 0;

    // Имя: parent + "c"
    int nl = 0;
    while (parent->name[nl] && nl < TASK_NAME_MAX - 2) {
        child->name[nl] = parent->name[nl];
        nl++;
    }
    child->name[nl++] = 'c';
    child->name[nl]   = 0;

    // 3. Безопасный клон дескрипторов
    fds_init(child->fds);
    for (int i = 0; i < TASK_MAX_FDS; i++) {
        if (parent->fds[i].used) {
            child->fds[i] = parent->fds[i];
            if (!task_fd_retain(&child->fds[i])) {
                // Откат: освобождаем только то, что успели зарезервировать
                for (int j = 0; j < i; j++) {
                    if (child->fds[j].used) task_fd_release(&child->fds[j]);
                }
                cred_free(child->cred);
                for (uint64_t j = 0; j < kpages; j++) phys_free_page(kstack + j * PAGE_SIZE);
                kfree(child);
                return 0;
            }
        }
    }

    // 4. Копирование kernel-стека (фрейма)
    uint64_t kstack_top = (uint64_t)(kstack + kpages * PAGE_SIZE);
    uint64_t frame_sp   = (kstack_top - FRAME_SIZE) & ~0xFull;

    uint64_t *cf = (uint64_t *)frame_sp;
    uint64_t *pf = (uint64_t *)parent_frame_sp;
    for (int i = 0; i < (int)(FRAME_SIZE / 8); i++) cf[i] = pf[i];

    // Ребёнок видит fork() == 0.
    cf[0x000 / 8] = 0;
    child->sp_saved = frame_sp;
    
    return child;
}'''

# Находим и заменяем функцию
pattern = r'task_t \*task_fork_clone\(task_t \*parent, uint64_t new_l0, uint16_t new_asid,\s*uint64_t parent_frame_sp\)\s*\{.*?\n\}\s*(?=\n\w|\n//|\Z)'

if re.search(pattern, content, re.DOTALL):
    content = re.sub(pattern, new_func + '\n', content, flags=re.DOTALL)
    with open('src/task.c', 'w') as f:
        f.write(content)
    print("  -> src/task.c: task_fork_clone безопасно переписан")
else:
    print("  -> [WARN] Не удалось найти task_fork_clone для автозамены. Проверь файл вручную.")

print("[OK] Python-модификации завершены!")
PYEOF

echo "[4/4] Делаем скрипт исполняемым и очищаем временные файлы..."
chmod +x apply_smp_fixes.sh
echo "✅ Все изменения успешно применены!"
