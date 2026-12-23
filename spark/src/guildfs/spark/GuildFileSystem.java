package guildfs.spark;

import java.io.*;
import java.net.Socket;
import java.net.URI;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.*;
import java.util.function.Consumer;
import org.apache.hadoop.conf.Configuration;
import org.apache.hadoop.fs.*;
import org.apache.hadoop.fs.permission.FsPermission;
import org.apache.hadoop.util.Progressable;

// gfs:// paths as a Hadoop FileSystem, a client of the backend's local interface (docs/LocalInterface.md).
// folders are path prefixes: one exists while a file lies under it
public class GuildFileSystem extends FileSystem{
	static final int CHUNK = 1 << 20;  // the most raw bytes in one frame
	static final int READ_AHEAD = 4 << 20;
	static final long SEGMENT = 64L << 20;
	private URI uri;
	private java.nio.file.Path state;
	private String storageClass;
	private Path work = new Path("/");

	// finds the backend: fs.gfs.state, else $GUILDFS_STATE
	@Override
	public void initialize(URI name, Configuration conf) throws IOException{
		super.initialize(name, conf);
		setConf(conf);
		uri = URI.create("gfs://" + (name.getAuthority() == null ? "" : name.getAuthority()) + "/");
		String dir = conf.get("fs.gfs.state", System.getenv("GUILDFS_STATE"));
		if (dir == null){
			throw new IOException("gfs: set fs.gfs.state or GUILDFS_STATE to the backend's state directory");
		}
		state = java.nio.file.Path.of(dir);
		storageClass = conf.get("fs.gfs.class", "swarm");
	}

	@Override
	public String getScheme(){
		return "gfs";
	}

	@Override
	public URI getUri(){
		return uri;
	}

	@Override
	public Path getWorkingDirectory(){
		return work;
	}

	@Override
	public void setWorkingDirectory(Path dir){
		work = makeQualified(dir);
	}

	// the guild's path of a Hadoop path: no leading slash, "" for the root
	String key(Path p){
		String path = (p.isAbsolute() ? p : new Path(work, p)).toUri().getPath();
		return path.replaceAll("^/+", "").replaceAll("/+$", "");
	}

	Path path(String key){
		return makeQualified(new Path("/" + key));
	}

	// the files at `key` and under it, as `ls` gives them
	List<Map<String, String>> files(String key) throws IOException{
		List<Map<String, String>> out = new ArrayList<>();
		try (Link link = new Link(state)){
			link.call(null, out::add, "op", "ls", "prefix", key);
		}
		out.removeIf(e -> !(key.isEmpty() || e.get("path").equals(key) || e.get("path").startsWith(key + "/")));
		return out;
	}

	FileStatus file(Map<String, String> e){
		long size = Long.parseLong(e.get("size"));
		short holders = Short.parseShort(e.getOrDefault("holders", "1"));
		long written = Long.parseLong(e.getOrDefault("written_us", "0")) / 1000;
		return new FileStatus(size, false, holders, SEGMENT, written, path(e.get("path")));
	}

	FileStatus folder(String key){
		return new FileStatus(0, true, 0, 0, 0, path(key));
	}

	@Override
	public FileStatus getFileStatus(Path p) throws IOException{
		String key = key(p);
		List<Map<String, String>> found = files(key);
		for (Map<String, String> e : found){
			if (e.get("path").equals(key)){
				return file(e);
			}
		}
		if (key.isEmpty() || !found.isEmpty()){
			return folder(key);
		}
		throw new FileNotFoundException("gfs: no file or folder " + p);
	}

	@Override
	public FileStatus[] listStatus(Path p) throws IOException{
		String key = key(p);
		String under = key.isEmpty() ? "" : key + "/";
		Map<String, FileStatus> children = new TreeMap<>();
		List<Map<String, String>> found = files(key);
		for (Map<String, String> e : found){
			String path = e.get("path");
			if (path.equals(key)){
				return new FileStatus[]{file(e)};
			}
			int slash = path.indexOf('/', under.length());
			if (slash < 0){
				children.put(path, file(e));
			} else{
				children.putIfAbsent(path.substring(0, slash), folder(path.substring(0, slash)));
			}
		}
		if (found.isEmpty() && !key.isEmpty()){
			throw new FileNotFoundException("gfs: no file or folder " + p);
		}
		return children.values().toArray(new FileStatus[0]);
	}

	// nothing to store: a folder exists once a file is put under it
	@Override
	public boolean mkdirs(Path p, FsPermission permission) throws IOException{
		return true;
	}

	@Override
	public FSDataInputStream open(Path p, int bufferSize) throws IOException{
		FileStatus status = getFileStatus(p);
		if (status.isDirectory()){
			throw new FileNotFoundException("gfs: " + p + " is a folder");
		}
		return new FSDataInputStream(new Reader(key(p), status.getLen()));
	}

	@Override
	public FSDataOutputStream create(Path p, FsPermission permission, boolean overwrite, int bufferSize,
	                                 short replication, long blockSize, Progressable progress) throws IOException{
		if (!overwrite && exists(p)){
			throw new FileAlreadyExistsException("gfs: " + p + " exists");
		}
		return new FSDataOutputStream(new Writer(key(p)), statistics);
	}

	@Override
	public FSDataOutputStream append(Path p, int bufferSize, Progressable progress) throws IOException{
		throw new IOException("gfs: no append; a file is put whole");
	}

	// each file at or under the path; a folder with files only when recursive
	@Override
	public boolean delete(Path p, boolean recursive) throws IOException{
		String key = key(p);
		List<Map<String, String>> found = files(key);
		if (!recursive && found.stream().anyMatch(e -> !e.get("path").equals(key))){
			throw new IOException("gfs: " + p + " is a folder with files");
		}
		try (Link link = new Link(state)){
			for (Map<String, String> e : found){
				Map<String, String> done = link.call(null, null, "op", "rm", "path", e.get("path"));
				if (!"true".equals(done.get("deleted"))){
					throw new IOException("gfs: deleting " + e.get("path") + " waits for its approvers");
				}
			}
		}
		return !found.isEmpty();
	}

	// renames each file through the backend, which moves no byte; into `dst` when it is a folder
	@Override
	public boolean rename(Path src, Path dst) throws IOException{
		String from = key(src);
		String to = key(dst);
		List<Map<String, String>> found = files(from);
		if (found.isEmpty() || from.isEmpty() || to.equals(from) || to.startsWith(from + "/")){
			return false;
		}
		if (exists(dst)){
			if (getFileStatus(dst).isFile()){
				return false;
			}
			to = (to.isEmpty() ? "" : to + "/") + src.getName();
			if (exists(path(to))){
				return false;
			}
		}
		try (Link link = new Link(state)){
			for (Map<String, String> e : found){
				String path = e.get("path");
				link.call(null, null, "op", "rename", "from", path, "to", to + path.substring(from.length()));
			}
		}
		return true;
	}

	// a block per segment in [start, start + len), its hosts the peers holding a unit of it
	@Override
	public BlockLocation[] getFileBlockLocations(FileStatus status, long start, long len) throws IOException{
		if (status == null || start >= status.getLen() || status.isDirectory()){
			return new BlockLocation[0];
		}
		Map<String, String> address = new HashMap<>();
		List<BlockLocation> blocks = new ArrayList<>();
		try (Link link = new Link(state)){
			link.call(null, item -> {
				if ("peer".equals(item.get("kind"))){
					address.put(item.get("id"), item.getOrDefault("address", ""));
				}
			}, "op", "graph");
			link.call(null, item -> {
				long offset = Long.parseLong(item.get("offset"));
				long length = Long.parseLong(item.get("length"));
				if (offset < start + len && start < offset + length){
					blocks.add(block(item.get("holders"), address, offset, length));
				}
			}, "op", "blocks", "path", key(status.getPath()));
		}
		return blocks.toArray(new BlockLocation[0]);
	}

	// the block of the holders' addresses; a learnt peer's id is the start of its key
	static BlockLocation block(String holders, Map<String, String> address, long offset, long length){
		Set<String> names = new LinkedHashSet<>();
		Set<String> hosts = new LinkedHashSet<>();
		for (String holder : holders.split(",")){
			for (Map.Entry<String, String> peer : address.entrySet()){
				String at = peer.getValue();
				if (!at.isEmpty() && !peer.getKey().isEmpty() && holder.startsWith(peer.getKey())){
					names.add(at);
					hosts.add(at.contains(":") ? at.substring(0, at.lastIndexOf(':')) : at);
				}
			}
		}
		return new BlockLocation(names.toArray(new String[0]), hosts.toArray(new String[0]), offset, length);
	}

	// puts a local file whole: its size first, then data frames
	void put(String key, File local) throws IOException{
		long size = local.length();
		try (Link link = new Link(state); InputStream in = new FileInputStream(local)){
			link.send("op", "put", "path", key, "class", storageClass, "size", Long.toString(size));
			byte[] chunk = new byte[CHUNK];
			for (long sent = 0; sent < size;){
				int n = in.readNBytes(chunk, 0, (int)Math.min(CHUNK, size - sent));
				if (n == 0){
					throw new IOException("gfs: " + local + " shrank while it was put");
				}
				link.send("item", "data", "bytes", Integer.toString(n));
				link.out.write(chunk, 0, n);
				sent += n;
			}
			link.call(null, null);
		}
	}

	// a connection to the backend, past its hello
	static class Link implements Closeable{
		final Socket socket;
		final DataInputStream in;
		final DataOutputStream out;

		Link(java.nio.file.Path state) throws IOException{
			String port;
			String token;
			try{
				port = Files.readString(state.resolve("backend.port")).trim();
				token = Files.readString(state.resolve("backend.token")).trim();
			} catch (IOException e){
				throw new IOException("gfs: no backend runs for " + state + ": start one with `guildfs start`", e);
			}
			socket = new Socket("127.0.0.1", Integer.parseInt(port));
			socket.setSoTimeout(300_000);
			socket.setTcpNoDelay(true);  // a small frame leaves at once, as the command's does
			in = new DataInputStream(new BufferedInputStream(socket.getInputStream(), CHUNK));
			out = new DataOutputStream(new BufferedOutputStream(socket.getOutputStream(), CHUNK));
			call(null, null, "op", "hello", "token", token, "version", "1");
		}

		// a header: keys and values in turn, each ending in a NUL byte
		void send(String... fields) throws IOException{
			ByteArrayOutputStream header = new ByteArrayOutputStream();
			for (String f : fields){
				header.writeBytes(f.getBytes(StandardCharsets.UTF_8));
				header.write(0);
			}
			out.writeInt(header.size());
			header.writeTo(out);
		}

		// sends a request, if any, and reads its answer: data to `sink`, other items to `each`; the last frame
		Map<String, String> call(Consumer<byte[]> sink, Consumer<Map<String, String>> each, String... request)
			throws IOException{
			if (request.length > 0){
				send(request);
			}
			out.flush();
			while (true){
				byte[] raw = new byte[in.readInt()];
				in.readFully(raw);
				Map<String, String> header = new HashMap<>();
				String[] parts = new String(raw, StandardCharsets.UTF_8).split("\0", -1);
				for (int i = 0; i + 1 < parts.length; i += 2){
					header.put(parts[i], parts[i + 1]);
				}
				byte[] data = in.readNBytes(Integer.parseInt(header.getOrDefault("bytes", "0")));
				String item = header.get("item");
				if (item == null){
					if (!"true".equals(header.get("ok"))){
						throw new IOException("gfs: " + header.get("error") + " (" + header.get("code") + ")");
					}
					return header;
				} else if (item.equals("data") && sink != null){
					sink.accept(data);
				} else if (!item.equals("data") && each != null){
					each.accept(header);
				}
			}
		}

		@Override
		public void close() throws IOException{
			socket.close();
		}
	}

	// a file read by ranges of READ_AHEAD bytes, over one connection; a new version midway fails it
	class Reader extends FSInputStream{
		final String key;
		final long size;
		Link link;
		byte[] buffer = new byte[0];
		long start;
		long pos;
		String version;

		Reader(String key, long size){
			this.key = key;
			this.size = size;
		}

		void fill() throws IOException{
			long length = Math.min(READ_AHEAD, size - pos);
			ByteArrayOutputStream got = new ByteArrayOutputStream((int)length);
			try{
				if (link == null){
					link = new Link(state);
				}
				Map<String, String> last = link.call(got::writeBytes, null, "op", "read", "path", key, "offset",
				                                     Long.toString(pos), "length", Long.toString(length));
				if (version != null && !version.equals(last.get("version"))){
					throw new IOException("gfs: " + key + " changed while it was read");
				}
				version = last.get("version");
			} catch (IOException e){
				close();
				throw e;
			}
			if (got.size() == 0){
				throw new EOFException("gfs: " + key + " ends before " + size + " bytes");
			}
			buffer = got.toByteArray();
			start = pos;
		}

		@Override
		public int read(byte[] b, int off, int len) throws IOException{
			if (len == 0){
				return 0;
			}
			if (pos >= size){
				return -1;
			}
			if (pos < start || pos >= start + buffer.length){
				fill();
			}
			int n = (int)Math.min(len, start + buffer.length - pos);
			System.arraycopy(buffer, (int)(pos - start), b, off, n);
			pos += n;
			if (statistics != null){
				statistics.incrementBytesRead(n);
			}
			return n;
		}

		@Override
		public int read() throws IOException{
			byte[] one = new byte[1];
			return read(one, 0, 1) < 0 ? -1 : one[0] & 0xff;
		}

		@Override
		public void seek(long to) throws IOException{
			if (to < 0 || to > size){
				throw new EOFException("gfs: seek to " + to + " in " + key + " of " + size + " bytes");
			}
			pos = to;
		}

		@Override
		public long getPos(){
			return pos;
		}

		@Override
		public boolean seekToNewSource(long target){
			return false;
		}

		@Override
		public void close() throws IOException{
			if (link != null){
				link.close();
				link = null;
			}
		}
	}

	// bytes spooled to a local file under java.io.tmpdir, put whole at close
	class Writer extends OutputStream{
		final String key;
		final File spool;
		final OutputStream out;
		boolean closed;

		Writer(String key) throws IOException{
			this.key = key;
			spool = File.createTempFile("gfs-", ".spool");
			out = new BufferedOutputStream(new FileOutputStream(spool), 1 << 16);
		}

		@Override
		public void write(int b) throws IOException{
			out.write(b);
		}

		@Override
		public void write(byte[] b, int off, int len) throws IOException{
			out.write(b, off, len);
		}

		@Override
		public void close() throws IOException{
			if (closed){
				return;
			}
			closed = true;
			try{
				out.close();
				put(key, spool);
			} finally{
				spool.delete();
			}
		}
	}
}
