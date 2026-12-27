(* Test 5: Heavy allocation across 4 domains to verify STW GC safety
   when domains are parked in the model checker scheduler. *)
let () =
  let total = Atomic.make 0 in
  let m = Mutex.create () in
  let acc = ref 0 in
  let worker id =
    let local_sum = ref 0 in
    for i = 1 to 200 do
      (* Allocate lists & arrays to trigger minor and major STW GCs *)
      let arr = Array.init 256 (fun j -> (id + i + j) land 0xff) in
      local_sum := !local_sum + arr.(i mod 256);
      if i mod 50 = 0 then begin
        ignore (Atomic.fetch_and_add total 1);
        Mutex.lock m;
        acc := !acc + 1;
        Mutex.unlock m
      end
    done;
    !local_sum
  in
  let domains = Array.init 4 (fun id -> Domain.spawn (fun () -> worker id)) in
  let _results = Array.map Domain.join domains in
  assert (Atomic.get total = 16);
  assert (!acc = 16)
