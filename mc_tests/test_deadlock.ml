(* Test 2: Classic AB/BA lock-order deadlock (caught in sync mode) *)
let () =
  let m1 = Mutex.create () in
  let m2 = Mutex.create () in
  let d1 = Domain.spawn (fun () ->
    Mutex.lock m1;
    Mutex.lock m2;
    Mutex.unlock m2;
    Mutex.unlock m1
  ) in
  let d2 = Domain.spawn (fun () ->
    Mutex.lock m2;
    Mutex.lock m1;
    Mutex.unlock m1;
    Mutex.unlock m2
  ) in
  Domain.join d1;
  Domain.join d2
