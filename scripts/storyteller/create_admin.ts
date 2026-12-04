// Creates the first Storyteller admin (reader/secret) in the dev database.
// Copy into applications/web, load .env.development, run with `npx tsx`.
import { hash } from "argon2"
import { createAdminUser } from "@/database/users"
await createAdminUser("reader", "Reader", "reader@example.com", await hash("secret"))
console.log("admin created")
process.exit(0)
