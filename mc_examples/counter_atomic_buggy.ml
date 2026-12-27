(* Buggy lock-free counter using separate Atomic.get + Atomic.set.
   Even though each individual operation is atomic, the read-modify-write
   is not atomic as a whole. Caught by ocamlmc even in granularity=sync (-g sync). *)

let num_domains = 2
let increments_per_domain = 2

let () =
  let counter = Atomic.make 0 in
  let worker () =
    for _ = 1 to increments_per_domain do
      let v = Atomic.get counter in
      Atomic.set counter (v + 1)
    done
  in
  let domains = Array.init num_domains (fun _ -> Domain.spawn worker) in
  Array.iter Domain.join domains;
  let expected = num_domains * increments_per_domain in
  let final = Atomic.get counter in
  if final <> expected then begin
    Printf.eprintf "[counter_atomic_buggy] BUG: counter = %d, expected %d\n%!"
      final expected;
    exit 1
  end
