use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::thread;

/// Runs `run` on the items on up to `threads` threads, up to the first result that `last` accepts.
/// Items are claimed in order, so all before that one have finished too.
pub(crate) fn in_order<T: Sync, R: Send>(
    threads: usize,
    items: &[T],
    run: impl Fn(&T) -> R + Sync,
    last: impl Fn(&R) -> bool + Sync,
) -> Vec<R> {
    let next = AtomicUsize::new(0);
    let stop = AtomicBool::new(false);
    let work = || {
        let mut done = Vec::new();
        while !stop.load(Ordering::Relaxed) {
            let index = next.fetch_add(1, Ordering::Relaxed);
            let Some(item) = items.get(index) else {
                break;
            };
            let result = run(item);
            if last(&result) {
                stop.store(true, Ordering::Relaxed);
            }
            done.push((index, result));
        }
        done
    };
    let mut done = thread::scope(|scope| {
        let others: Vec<_> = (1..threads.min(items.len()))
            // Without a thread to spare, the ones there are do the work.
            .map_while(|_| thread::Builder::new().spawn_scoped(scope, work).ok())
            .collect();
        let mut done = work();
        for other in others {
            done.extend(
                other
                    .join()
                    .unwrap_or_else(|e| std::panic::resume_unwind(e)),
            );
        }
        done
    });
    done.sort_unstable_by_key(|(index, _)| *index);
    if let Some(end) = done.iter().position(|(_, result)| last(result)) {
        done.truncate(end + 1);
    }
    done.into_iter().map(|(_, result)| result).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn threads_keep_the_order_of_the_items() {
        let items: Vec<usize> = (0..1000).collect();
        for threads in [1, 2, 4, 9] {
            assert_eq!(
                in_order(threads, &items, |&i| i * 2, |_| false),
                items.iter().map(|i| i * 2).collect::<Vec<_>>()
            );
        }
        assert!(in_order(4, &items[..0], |&i| i, |_| false).is_empty());
    }

    #[test]
    fn the_first_error_is_reported_even_if_a_later_one_comes_first() {
        let items: Vec<usize> = (0..1000).collect();
        for threads in [1, 2, 4, 9] {
            let reached = AtomicUsize::new(0);
            let results = in_order(
                threads,
                &items,
                |&i| {
                    reached.fetch_max(i, Ordering::Relaxed);
                    if i == 100 {
                        thread::sleep(std::time::Duration::from_millis(20));
                    }
                    if i >= 100 { Err(i) } else { Ok(i) }
                },
                Result::is_err,
            );
            assert_eq!(results.len(), 101, "{threads} threads");
            assert_eq!(results[100], Err(100));
            // Work that had not started is left alone.
            assert!(reached.into_inner() < 100 + threads);
        }
    }
}
