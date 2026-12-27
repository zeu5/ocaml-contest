(* Test 4: Correctly synchronized producer-consumer using Mutex, Condition,
   Semaphore, and Atomic. Should pass all iterations in both sync & full modes. *)
let () =
  let m = Mutex.create () in
  let c = Condition.create () in
  let q = Queue.create () in
  let done_flag = ref false in
  let sem = Semaphore.Counting.make 0 in
  let sum = Atomic.make 0 in

  let producer = Domain.spawn (fun () ->
    for i = 1 to 10 do
      Mutex.lock m;
      Queue.push i q;
      Condition.signal c;
      Mutex.unlock m;
      Semaphore.Counting.release sem
    done;
    Mutex.lock m;
    done_flag := true;
    Condition.broadcast c;
    Mutex.unlock m
  ) in

  let consumer = Domain.spawn (fun () ->
    let rec loop () =
      Mutex.lock m;
      while Queue.is_empty q && not !done_flag do
        Condition.wait c m
      done;
      if not (Queue.is_empty q) then begin
        let x = Queue.pop q in
        Mutex.unlock m;
        Semaphore.Counting.acquire sem;
        ignore (Atomic.fetch_and_add sum x);
        loop ()
      end else begin
        Mutex.unlock m
      end
    in
    loop ()
  ) in

  Domain.join producer;
  Domain.join consumer;
  let total = Atomic.get sum in
  if total <> 55 then begin
    Printf.eprintf "Expected sum 55, got %d\n%!" total;
    exit 1
  end
