(* Concurrent bank transfer with inconsistent lock ordering (AB/BA deadlock).
   Domain 1 transfers A -> B (locks A then B).
   Domain 2 transfers B -> A (locks B then A).
   Caught as a DEADLOCK (exit code 42) in granularity=sync (-g sync). *)

type account = {
  mutable balance : int;
  lock : Mutex.t;
}

let transfer ~src ~dst amount =
  Mutex.lock src.lock;
  Mutex.lock dst.lock;
  src.balance <- src.balance - amount;
  dst.balance <- dst.balance + amount;
  Mutex.unlock dst.lock;
  Mutex.unlock src.lock

let () =
  let acc_a = { balance = 100; lock = Mutex.create () } in
  let acc_b = { balance = 100; lock = Mutex.create () } in
  let d1 = Domain.spawn (fun () -> transfer ~src:acc_a ~dst:acc_b 25) in
  let d2 = Domain.spawn (fun () -> transfer ~src:acc_b ~dst:acc_a 10) in
  Domain.join d1;
  Domain.join d2;
  assert (acc_a.balance + acc_b.balance = 200)
